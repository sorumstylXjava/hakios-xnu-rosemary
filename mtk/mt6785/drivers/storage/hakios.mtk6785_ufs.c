/*
 * The MT6785's UFS, read only: the partition "xnusys" of the first logical unit whose GPT
 * carries it, as /dev/ufs0 (and /dev/rufs0), or, with boot-arg ufs_root=1, as the root.
 *
 * Android's device tree says where the controller is (mediatek/mt6785.dts):
 *   ufshci@11270000  compatible "mediatek,mt8183-ufshci", size 0x2300, GIC_SPI 104 level low
 *   phy@11fa0000     the UFS PHY, which LK has already brought up
 *
 * Nothing here sets up the PHY, the clocks or the link: LK has read Android's boot image
 * through this controller before starting us, so the link is up. What this driver does is take
 * the host over -- stop its request list, give it ours, restore the doorbell -- and then send
 * SCSI READ CAPACITY(10), TEST UNIT READY and READ(10) through a single UTP task. Interrupts are
 * left off and the completion is polled.
 *
 * The UTP task's shape and the takeover sequence are the ones the begonia port measured on the
 * same SoC (kernel/bsd/dev/begonia_ufs.c in tuxymuxy/ios-begonia, APSL 2.0, adapted from
 * ios-sweet patch 0028); the GPT walk and the BSD disk are this tree's.
 *
 * READ ONLY BY CONSTRUCTION. Opening for writing is refused, the strategy routine refuses
 * B_WRITE, and the only SCSI operations this file can send are READ CAPACITY(10), TEST UNIT
 * READY, REQUEST SENSE and READ(10). No WRITE(10), no UNMAP, no formatting, no query that
 * changes the device.
 */
/* APSL 2.0: the UTP/PRDT command submission is adapted from ios-sweet patch 0028, copyright dipa-studio. */
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/disk.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>

/*
 * osfmk/arm/pmap/pmap.h:500 declares it, but that internal header is not among the exported ones
 * a driver sees; the declaration is repeated here, unchanged. pmap_extract is the x86_64 spelling
 * and has no arm64 implementation.
 */
extern ppnum_t pmap_find_phys(pmap_t map, addr64_t va);
#include <machine/machine_routines.h>
#include <arm/caches_internal.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

#define UFSHCI_PHYS         0x11270000ULL
#define UFSHCI_SIZE         0x2300ULL
#define UFS_DEFAULT_PART    "xnusys"
#define UFS_MAX_LUN         8

/* JESD223 UFSHCI registers (the same block the MT8183-compatible node describes) */
#define REG_IS              0x20
#define REG_IE              0x24
#define REG_HCS             0x30
#define REG_HCE             0x34
#define REG_UTRLBA          0x50
#define REG_UTRLBAU         0x54
#define REG_UTRLDBR         0x58
#define REG_UTRLCLR         0x5c
#define REG_UTRLRSR         0x60

#define HCS_DP              (1u << 0)
#define HCS_UTRLRDY         (1u << 1)

#define BOUNCE_SIZE         (1u << 20)
#define PRDT_CHUNK          (256u << 10)        /* PRDT byte count field: 18 bits */
#define PRDT_MAX            (BOUNCE_SIZE / PRDT_CHUNK)
#define CMD_TIMEOUT_NS      (5ull * NSEC_PER_SEC)

/* One UTP task: UTRD, its UCD (command + response UPIU), and the PRDT inside the UCD. */
struct utrd {
	uint32_t dw0, dw1, dw2, dw3;
	uint32_t ucdba, ucdbau;
	uint32_t resp;          /* [31:16] response UPIU offset, [15:0] length, DWORDs */
	uint32_t prdt;          /* [31:16] PRDT offset (DWORDs), [15:0] entries */
};

struct ucd {
	uint8_t cmd[512];
	uint8_t resp[512];
	struct {
		uint32_t addr_lo, addr_hi, rsvd, dbc;
	} prdt[PRDT_MAX];
};

#define DMA_UTRL            0x0000              /* 1 KiB aligned */
#define DMA_UCD             0x1000              /* 128 byte aligned */
#define DMA_BOUNCE          0x4000
#define DMA_SIZE            (DMA_BOUNCE + BOUNCE_SIZE)

static struct {
	vm_offset_t regs;
	vm_offset_t dma;
	uint64_t dma_pa;
	uint8_t lun;
	uint8_t tag;
	uint32_t lbs;                           /* the unit's logical block size: 512 or 4096 */
	uint64_t part_lba, part_bytes;          /* xnusys, in the unit's blocks and in bytes */
	uint32_t bsize;                         /* the BSD disk's block size: 512 */
	int bmajor, cmajor;
	bool ready;
} su = {
	.bmajor = -1,                           /* 0 would look like a major number */
	.cmajor = -1,
};

static LCK_GRP_DECLARE(ufs_lck_grp, "hakios-mtk6785-ufs");
static LCK_MTX_DECLARE(ufs_lock, &ufs_lck_grp);
static uint64_t ufs_reads, ufs_blocks_read, ufs_errors;
static const char *ufs_failed;

static inline uint32_t
ufs_rd(uint32_t off)
{
	return *(volatile uint32_t *)(su.regs + off);
}

static inline void
ufs_wr(uint32_t off, uint32_t value)
{
	*(volatile uint32_t *)(su.regs + off) = value;
}

static void
dma_sync(uint32_t off, uint32_t len)
{
	flush_dcache64((addr64_t)(su.dma_pa + off), len, TRUE);
}

/* unaligned little-endian reads out of the GPT bytes */
static uint32_t
le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t
le64(const uint8_t *p)
{
	return (uint64_t)le32(p) | (uint64_t)le32(p + 4) << 32;
}

static uint32_t
be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | (uint32_t)p[3];
}

/*
 * One SCSI command in slot 0, its data (if any) to/from the bounce buffer. READ direction
 * only: `write` is always false here, and the check is kept so that no future edit can turn
 * this into a writer by accident.
 */
static int
ufs_scsi(const uint8_t *cdb, unsigned cdb_len, uint32_t len, bool write)
{
	struct utrd *utrd = (struct utrd *)(su.dma + DMA_UTRL);
	struct ucd *ucd = (struct ucd *)(su.dma + DMA_UCD);
	uint64_t ucd_pa = su.dma_pa + DMA_UCD, bounce_pa = su.dma_pa + DMA_BOUNCE;
	uint64_t deadline;

	if (write || len > BOUNCE_SIZE || cdb_len == 0 || cdb_len > 16) {
		return EPERM;
	}
	if (cdb[0] != 0x00 && cdb[0] != 0x03 && cdb[0] != 0x25 && cdb[0] != 0x28) {
		return EPERM;                   /* TEST UNIT READY, REQUEST SENSE, READ CAPACITY(10), READ(10) */
	}
	if (ufs_rd(REG_UTRLBA) != (uint32_t)su.dma_pa ||
	    ufs_rd(REG_UTRLBAU) != (uint32_t)(su.dma_pa >> 32) || !(ufs_rd(REG_UTRLRSR) & 1)) {
		return EIO;
	}
	bzero(utrd, sizeof(*utrd));
	bzero(ucd, sizeof(*ucd));

	ucd->cmd[0] = 0x01;                     /* COMMAND UPIU */
	ucd->cmd[1] = len ? 0x40 : 0x00;        /* data in, or none */
	ucd->cmd[2] = su.lun;
	ucd->cmd[3] = ++su.tag;
	ucd->cmd[12] = (uint8_t)(len >> 24);
	ucd->cmd[13] = (uint8_t)(len >> 16);
	ucd->cmd[14] = (uint8_t)(len >> 8);
	ucd->cmd[15] = (uint8_t)len;
	memcpy(&ucd->cmd[16], cdb, cdb_len);

	utrd->dw0 = (1u << 28) | ((len ? 2u : 0u) << 25) | (1u << 24);
	utrd->dw2 = 0x0f;                       /* OCS invalid until updated */
	utrd->ucdba = (uint32_t)ucd_pa;
	utrd->ucdbau = (uint32_t)(ucd_pa >> 32);
	utrd->resp = (512u / 4) << 16 | (512u / 4);
	if (len) {
		uint32_t n = 0;

		for (uint32_t done = 0; done < len; done += PRDT_CHUNK, n++) {
			uint32_t chunk = MIN(PRDT_CHUNK, len - done);

			ucd->prdt[n].addr_lo = (uint32_t)(bounce_pa + done);
			ucd->prdt[n].addr_hi = (uint32_t)((bounce_pa + done) >> 32);
			ucd->prdt[n].dbc = chunk - 1;
		}
		utrd->prdt = (1024u / 4) << 16 | n;
	}

	dma_sync(DMA_UTRL, sizeof(*utrd));
	dma_sync(DMA_UCD, sizeof(*ucd));
	if (len) {
		dma_sync(DMA_BOUNCE, len);
	}
	__builtin_arm_dsb(0xf);

	ufs_wr(REG_UTRLDBR, 1);
	nanoseconds_to_absolutetime(CMD_TIMEOUT_NS, &deadline);
	deadline += mach_absolute_time();
	while (ufs_rd(REG_UTRLDBR) & 1) {
		if (mach_absolute_time() > deadline) {
			ufs_wr(REG_UTRLCLR, ~1u);
			printf("mtk6785ufs: command 0x%02x timed out\n", cdb[0]);
			return ETIMEDOUT;
		}
		delay(1);
	}
	__builtin_arm_dsb(0xf);
	ufs_wr(REG_IS, ufs_rd(REG_IS));         /* acknowledge completion status */

	dma_sync(DMA_UTRL, sizeof(*utrd));
	dma_sync(DMA_UCD, sizeof(*ucd));
	if (len) {
		dma_sync(DMA_BOUNCE, len);
	}

	uint32_t ocs = utrd->dw2 & 0xff;
	if (ocs || ucd->resp[0] != 0x21 || ucd->resp[6] || ucd->resp[7]) {
		printf("mtk6785ufs: command 0x%02x failed: ocs 0x%x upiu 0x%x response 0x%x status 0x%x\n",
		    cdb[0], ocs, ucd->resp[0], ucd->resp[6], ucd->resp[7]);
		return EIO;
	}
	return 0;
}

/* READ(10) of count logical blocks at lba into the bounce buffer. */
static int
ufs_read_blocks(uint64_t lba, uint32_t count)
{
	uint32_t bytes;

	if (lba > UINT32_MAX || count == 0 || count > BOUNCE_SIZE / su.lbs) {
		return EINVAL;
	}
	bytes = count * su.lbs;
	uint8_t cdb[10] = {
		0x28, 0,
		(uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba,
		0, (uint8_t)(count >> 8), (uint8_t)count, 0
	};
	return ufs_scsi(cdb, sizeof(cdb), bytes, false);
}

static int
ufs_take_over_host(void)
{
	uint32_t hce = ufs_rd(REG_HCE), hcs = ufs_rd(REG_HCS);

	if (!(hce & 1) || !(hcs & HCS_DP) || !(hcs & HCS_UTRLRDY)) {
		printf("mtk6785ufs: host not ready (hce 0x%x hcs 0x%x)\n", hce, hcs);
		return ENXIO;
	}
	if (ufs_rd(REG_UTRLDBR)) {
		printf("mtk6785ufs: requests outstanding from the bootloader (0x%x)\n", ufs_rd(REG_UTRLDBR));
		return EBUSY;
	}
	ufs_wr(REG_IE, 0);                      /* polled operation */
	ufs_wr(REG_IS, ufs_rd(REG_IS));
	ufs_wr(REG_UTRLRSR, 0);
	uint64_t list = su.dma_pa + DMA_UTRL;

	ufs_wr(REG_UTRLBA, (uint32_t)list);
	ufs_wr(REG_UTRLBAU, (uint32_t)(list >> 32));
	ufs_wr(REG_UTRLRSR, 1);
	if (ufs_rd(REG_UTRLBA) != (uint32_t)list || ufs_rd(REG_UTRLBAU) != (uint32_t)(list >> 32) ||
	    !(ufs_rd(REG_UTRLRSR) & 1)) {
		printf("mtk6785ufs: host did not take our request list\n");
		return EIO;
	}
	return 0;
}

static bool
name_is(const uint8_t *name, uint32_t bytes, const char *want)
{
	uint32_t len = (uint32_t)strlen(want);

	for (uint32_t n = 0; n < len; n++) {
		if (n >= bytes / 2) {           /* the field is shorter than the name */
			return false;
		}
		if (name[2 * n] != (uint8_t)want[n] || name[2 * n + 1] != 0) {
			return false;
		}
	}
	/* a field of exactly 36 characters has no terminator at all */
	for (uint32_t n = len; n < bytes / 2; n++) {
		if (name[2 * n] != 0 || name[2 * n + 1] != 0) {
			return false;
		}
	}
	return true;
}

/*
 * The logical block size of the unit, from SCSI READ CAPACITY(10) -- a read-only query UFS
 * requires, not a guess from where a header happens to sit. Its eight data bytes are the last
 * logical block address and the block length, both big-endian.
 */
static bool
unit_block_size(void)
{
	static const uint8_t capacity[10] = { 0x25 };
	uint8_t *buf = (uint8_t *)(su.dma + DMA_BOUNCE);
	uint32_t last, lbs;

	if (ufs_scsi(capacity, sizeof(capacity), 8, false)) {
		return false;
	}
	last = be32(buf);
	lbs = be32(buf + 4);
	if (last == 0 || (lbs != 512 && lbs != 4096)) {
		printf("mtk6785ufs: LUN %u: READ CAPACITY says %u blocks of %u bytes; 512 or 4096 only\n",
		    su.lun, last, lbs);
		return false;
	}
	su.lbs = lbs;
	return true;
}

/*
 * Read the GPT header (LBA 1) and check that it is one: the signature, a sane header size, and
 * my_lba = 1, which no other block size would put there.
 */
static bool
read_gpt_header(void)
{
	uint8_t *buf = (uint8_t *)(su.dma + DMA_BOUNCE);
	const uint8_t *h = buf + su.lbs;
	uint32_t hdr_size;

	if (ufs_read_blocks(0, 2)) {
		return false;
	}
	hdr_size = le32(h + 12);
	if (memcmp(h, "EFI PART", 8) != 0 || hdr_size < 92 || hdr_size > su.lbs || le64(h + 24) != 1) {
		printf("mtk6785ufs: LUN %u: no GPT header at block 1 (%u-byte blocks)\n", su.lun, su.lbs);
		return false;
	}
	return true;
}

/*
 * Read the GPT of logical unit su.lun and find `want`. A unit that does not report 512- or
 * 4096-byte blocks, or has no GPT header where one belongs, is refused rather than guessed at.
 */
static bool
find_partition(const char *want)
{
	uint8_t *buf = (uint8_t *)(su.dma + DMA_BOUNCE);

	/* TEST UNIT READY: the first command after the bootloader may report a unit attention. */
	{
		static const uint8_t tur[6] = { 0x00 };
		int error = 0;

		for (int i = 0; i < 3 && (error = ufs_scsi(tur, sizeof(tur), 0, false)); i++) {
		}
		if (error) {
			return false;
		}
	}
	if (!unit_block_size() || !read_gpt_header()) {
		return false;
	}
	{
		uint32_t lbs = su.lbs;
		const uint8_t *hdr = buf + lbs;
		uint64_t entries_lba = le64(hdr + 72);
		uint32_t entries = le32(hdr + 80), entry_size = le32(hdr + 84);
		uint64_t bytes;

		if (entries == 0 || entries > 1024 || entry_size < 128 || entry_size > 1024) {
			printf("mtk6785ufs: LUN %u: GPT says %u entries of %u bytes\n", su.lun, entries, entry_size);
			return false;
		}
		bytes = (uint64_t)entries * entry_size;
		if (bytes > BOUNCE_SIZE) {
			return false;
		}
		uint32_t blocks = (uint32_t)((bytes + lbs - 1) / lbs);

		if (ufs_read_blocks(entries_lba, blocks)) {
			return false;
		}
		for (uint32_t i = 0; i < entries; i++) {
			const uint8_t *e = buf + (uint64_t)i * entry_size;
			bool used = false;

			for (unsigned g = 0; g < 16; g++) {
				used |= e[g] != 0;
			}
			if (!used) {
				continue;
			}
			if (!name_is(e + 56, 72, want)) {
				continue;
			}
			uint64_t first = le64(e + 32), last = le64(e + 40);

			if (first == 0 || last < first) {
				printf("mtk6785ufs: \"%s\" has no blocks (first %llu, last %llu)\n", want,
				    (unsigned long long)first, (unsigned long long)last);
				return false;
			}
			su.part_lba = first;
			su.part_bytes = (last - first + 1) * lbs;
			if (su.part_bytes < 512 || su.part_bytes % 512 != 0) {
				printf("mtk6785ufs: \"%s\" is %llu bytes, not a whole number of 512-byte blocks\n", want,
				    (unsigned long long)su.part_bytes);
				return false;
			}
			printf("mtk6785ufs: LUN %u, %u-byte blocks: \"%s\" at block %llu, %llu MB, read only\n", su.lun, lbs,
			    want, (unsigned long long)su.part_lba, (unsigned long long)(su.part_bytes >> 20));
			return true;
		}
	}
	printf("mtk6785ufs: LUN %u: GPT has no \"%s\" partition\n", su.lun, want);
	return false;
}

static bool
find_any_partition(void)
{
	char want[36] = UFS_DEFAULT_PART;
	uint32_t forced = 0;

	if (PE_parse_boot_argn("ufs_part", want, sizeof(want))) {
		want[sizeof(want) - 1] = 0;
	}
	if (PE_parse_boot_argn("ufs_lun", &forced, sizeof(forced)) && forced < UFS_MAX_LUN) {
		su.lun = (uint8_t)forced;
		return find_partition(want);
	}
	for (uint32_t lun = 0; lun < UFS_MAX_LUN; lun++) {
		su.lun = (uint8_t)lun;
		if (find_partition(want)) {
			return true;
		}
	}
	return false;
}

/* ---- the devices ---- */

static int
ufs_open(__unused dev_t dev, int flags, __unused int devtype, __unused proc_t p)
{
	if (!su.ready || minor(dev) != 0) {
		return ENXIO;
	}
	return (flags & FWRITE) ? EROFS : 0;
}

static int
ufs_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused proc_t p)
{
	return 0;
}

static void
ufs_strategy(buf_t bp)
{
	uint64_t block = (uint64_t)buf_blkno(bp);
	uint32_t count = buf_count(bp), done = 0;
	caddr_t vaddr = NULL;
	int error = 0;

	buf_setresid(bp, count);
	if (!(buf_flags(bp) & B_READ)) {
		error = EROFS;                  /* this device never writes */
		goto out;
	}
	if (!su.ready) {
		error = ENXIO;
		goto out;
	}
	if (block >= su.part_bytes / 512) {
		error = block == su.part_bytes / 512 ? 0 : EINVAL;
		goto out;
	}
	if (count > (su.part_bytes - block * 512)) {
		count = (uint32_t)(su.part_bytes - block * 512);
	}
	/* file systems can hand over pages with no kernel address yet: buf_map gives them one */
	if (count != 0 && buf_map(bp, &vaddr) != 0) {
		error = EIO;
		goto out;
	}
	lck_mtx_lock(&ufs_lock);
	while (done < count && error == 0) {
		uint64_t pos = block * 512 + done;
		uint64_t lba = su.part_lba + pos / su.lbs;
		uint32_t skip = (uint32_t)(pos % su.lbs);
		uint32_t want = MIN(count - done, BOUNCE_SIZE - skip);
		uint32_t blocks = (skip + want + su.lbs - 1) / su.lbs;

		if (blocks == 0 || blocks > BOUNCE_SIZE / su.lbs || ufs_read_blocks(lba, blocks)) {
			error = EIO;
			break;
		}
		memcpy(vaddr + done, (const void *)(su.dma + DMA_BOUNCE + skip), want);
		ufs_reads++;
		ufs_blocks_read += blocks;
		done += want;
	}
	lck_mtx_unlock(&ufs_lock);
	if (vaddr != NULL) {
		buf_unmap(bp);
	}
	buf_setresid(bp, buf_count(bp) - done);
	if (error) {
		ufs_errors++;
		printf("mtk6785ufs: block %llu, %u bytes: %s\n", (unsigned long long)block, count,
		    error == EROFS ? "read-only device" : "read failed");
	}
out:
	if (error) {
		buf_seterror(bp, error);
	}
	buf_biodone(bp);
}

static int
ufs_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int fflag, __unused proc_t p)
{
	switch (cmd) {
	case DKIOCGETBLOCKSIZE:
		*(uint32_t *)data = su.bsize;
		return 0;
	case DKIOCSETBLOCKSIZE:
		/* (spec_open sets 512 and back again, and takes a refusal for a broken device) */
		return *(uint32_t *)data == su.bsize ? 0 : EINVAL;
	case DKIOCGETBLOCKCOUNT:
		*(uint64_t *)data = su.part_bytes / su.bsize;
		return 0;
	case DKIOCISWRITABLE:
		*(uint32_t *)data = 0;
		return 0;
	case DKIOCGETMAXBLOCKCOUNTREAD:
		*(uint64_t *)data = BOUNCE_SIZE / su.bsize;
		return 0;
	default:
		return ENOTTY;
	}
}

static int
ufs_size(__unused dev_t dev)
{
	return (int)su.bsize;
}

static int
ufs_read(dev_t dev, struct uio *uio, __unused int ioflag)
{
	return physio(ufs_strategy, NULL, dev, B_READ, minphys, uio, (int)su.bsize);
}

static const struct bdevsw ufs_bdevsw = {
	.d_open     = ufs_open,
	.d_close    = ufs_close,
	.d_strategy = ufs_strategy,
	.d_ioctl    = ufs_ioctl,
	.d_dump     = eno_dump,
	.d_psize    = ufs_size,
	.d_type     = D_DISK,
};

static const struct cdevsw ufs_cdevsw = {
	.d_open       = ufs_open,
	.d_close      = ufs_close,
	.d_read       = ufs_read,
	.d_write      = eno_rdwrt,
	.d_ioctl      = ufs_ioctl,
	.d_stop       = eno_stop,
	.d_reset      = eno_reset,
	.d_ttys       = NULL,
	.d_select     = eno_select,
	.d_mmap       = eno_mmap,
	.d_strategy   = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type       = D_DISK,
};

static int
mtk6785_ufs_init(dev_t *root)
{
	if (su.ready) {
		*root = makedev(su.bmajor, 0);
		return 0;
	}
	if (su.bmajor >= 0) {
		return ENXIO;                   /* an earlier attempt got a major and then failed */
	}
	su.regs = ml_io_map(UFSHCI_PHYS, UFSHCI_SIZE);
	if (su.regs == 0) {
		printf("mtk6785ufs: cannot map the controller at %#llx\n", (unsigned long long)UFSHCI_PHYS);
		return ENXIO;
	}
	if (kmem_alloc_contig(kernel_map, &su.dma, DMA_SIZE, PAGE_MASK, 0, 0,
	    KMA_DATA | KMA_ZERO | KMA_PERMANENT, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("mtk6785ufs: no contiguous DMA memory\n");
		return ENOMEM;
	}
	ppnum_t pn = pmap_find_phys(kernel_pmap, (addr64_t)su.dma);

	if (!pn) {
		printf("mtk6785ufs: the DMA memory has no physical page\n");
		return ENOMEM;
	}
	su.dma_pa = ptoa_64(pn);
	su.bsize = 512;

	lck_mtx_lock(&ufs_lock);
	int error = ufs_take_over_host();

	if (!error && !find_any_partition()) {
		error = ENXIO;
	}
	lck_mtx_unlock(&ufs_lock);
	if (error) {
		ufs_failed = "no xnusys partition or the host refused the takeover";
		printf("mtk6785ufs: %s\n", ufs_failed);
		return error;
	}

	su.bmajor = bdevsw_add(-1, &ufs_bdevsw);
	if (su.bmajor < 0 || (su.cmajor = cdevsw_add_with_bdev(-1, &ufs_cdevsw, su.bmajor)) < 0) {
		printf("mtk6785ufs: no room among the devices (%d, %d)\n", su.bmajor, su.cmajor);
		return ENXIO;
	}
	su.ready = true;
	*root = makedev(su.bmajor, 0);
	return 0;
}

int
hakios_mtk_ufs_root(dev_t *root)
{
	return mtk6785_ufs_init(root);
}

void
hakios_mtk_ufs_devfs(void)
{
	dev_t root;

	/* Without ufs_root=1 nothing has looked for the partition yet: do it here, so /dev/ufs0 exists. */
	if (!su.ready && mtk6785_ufs_init(&root) != 0) {
		return;
	}
	if (su.bmajor < 0 || su.cmajor < 0) {
		return;
	}
	if (devfs_make_node(makedev(su.bmajor, 0), DEVFS_BLOCK, UID_ROOT, GID_OPERATOR, 0640, "ufs0") == NULL ||
	    devfs_make_node(makedev(su.cmajor, 0), DEVFS_CHAR, UID_ROOT, GID_OPERATOR, 0640, "rufs0") == NULL) {
		printf("mtk6785ufs: no /dev nodes\n");
	}
}

/* sysctl kern.hakios.ufs_mtk6785: how much it has read, and its errors */
static int
ufs_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char line[160];

	snprintf(line, sizeof(line), "ufs: %llu reads, %llu MB, %llu errors%s%s", ufs_reads,
	    ufs_blocks_read >> 11, ufs_errors, ufs_failed ? "; last: " : "", ufs_failed ? ufs_failed : "");
	return SYSCTL_OUT(req, line, strlen(line) + 1);
}

SYSCTL_DECL(_kern_hakios);
SYSCTL_PROC(_kern_hakios, OID_AUTO, ufs_mtk6785, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0,
    ufs_sysctl, "A", "the MT6785 UFS's reads so far");
