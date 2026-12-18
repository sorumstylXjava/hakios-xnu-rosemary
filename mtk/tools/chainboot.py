#!/usr/bin/env python3
"""
Put a bare-metal program in front of Android's kernel in a boot image (header v2).

  chainboot.py <android-boot.img> <program.bin> <out.img> [payload.bin]
                [--fw mcu=FILE] [--fw bt=FILE] [--fw wifi=FILE] [--fw mcupatch=FILE]

LK decompresses the kernel to 0x40080000 and enters it there. The new kernel is gzip of:
program.bin, padded to CHAIN_OFFSET, then Android's own (uncompressed) Image. The program runs
first and then moves the Image down to 0x40080000 and starts it (mtkloader/fbdiag.c). An optional
payload (mtkloader's "XNUP") follows the Image, 16-aligned. The program's own arm64 header gets
the Image's length in res2 (0x28), the payload's offset in res3 (0x30) and a covering image_size.
Everything else - header fields, cmdline, ramdisk, dtb - is copied from the Android image.

Larger files (the CONNSYS ROM patches, ~0.9 MB) must not grow the decompressed kernel: this LK
stops starting images whose decompressed blob passes some limit that 59,813,424 bytes already
sits close to. They ride in the staged boot image instead: appended after the dtb section and
covered by dtb_size, so LK reads them into SCRATCH_ADDR (target/k85v1_64/rules.mk 0x4E000000)
and copies only the FDT (fdt_totalsize) to tags_addr. mtkloader reads the table from there.
"""
import gzip
import hashlib
import struct
import sys
import zlib

CHAIN_OFFSET = 0x40000
BOOT_PARTITION = 32 << 20
FW_IDS = {'mcu': 1, 'bt': 2, 'wifi': 3, 'mcupatch': 4, 'wlanram': 5}   # drivers/core/hakios.mtk6785_rompatch.h


def pad(b, n):
    return b + b'\0' * (-len(b) % n)


def fw_table(files):
    """The "CFW2" table mtkloader looks for page-aligned inside the dtb section."""
    n = len(files)
    head = 16 + 16 * n
    body = b''
    entries = b''
    for name, blob in files:
        entries += struct.pack('<4I', FW_IDS[name], head + len(body), len(blob), 0)
        body += pad(blob, 16)
    return struct.pack('<4s3I', b'CFW2', n, head + len(body), 0) + entries + body


def main():
    args = sys.argv[1:]
    files = []
    while '--fw' in args:
        i = args.index('--fw')
        name, path = args[i + 1].split('=', 1)
        if name not in FW_IDS:
            raise SystemExit(f'--fw {args[i + 1]}: the name has to be mcu, bt, wifi, mcupatch or wlanram')
        files.append((name, open(path, 'rb').read()))
        del args[i:i + 2]
    src, prog_path, out = args[:3]
    payload = open(args[3], 'rb').read() if len(args) > 3 else b''
    d = open(src, 'rb').read()
    assert d[:8] == b'ANDROID!', 'not an Android boot image'
    ksize, _, rsize, _, ssize, _, _, page, hver = struct.unpack_from('<9I', d, 8)
    assert hver == 2, f'header v{hver}, expected 2'
    rdo_size = struct.unpack_from('<I', d, 1632)[0]
    dtb_size = struct.unpack_from('<I', d, 1648)[0]

    def pages(n):
        return (n + page - 1) // page * page

    off = page
    kernel = d[off:off + ksize]; off += pages(ksize)
    ramdisk = d[off:off + rsize]; off += pages(rsize)
    second = d[off:off + ssize]; off += pages(ssize)
    rdo = d[off:off + rdo_size]; off += pages(rdo_size)
    dtb = d[off:off + dtb_size]
    # The files go after the dtb section's own pages, and dtb_size covers them, so LK's
    # g_bimg_sz read brings them into SCRATCH_ADDR right behind the staged image.
    dtb_section = pad(dtb, page) + (pad(fw_table(files), page) if files else b'')

    appended = b''
    if kernel[:2] == b'\x1f\x8b':
        # MTK's images put the kernel's FDT after the gzip stream, not inside it: kernel_size in
        # the header covers both (Evolution X rosemary: gzip 12153380 + FDT 159105 of 12312485).
        # Decompress the first gzip member and keep what follows, byte for byte, after the new
        # stream. zlib, not gzip.decompress(), which would try to read the FDT as a second member.
        z = zlib.decompressobj(16 + zlib.MAX_WBITS)
        image = z.decompress(kernel)
        appended = z.unused_data
        if appended and appended[:4] != b'\xd0\x0d\xfe\xed':
            raise SystemExit(f'{src}: {len(appended)} bytes after the kernel gzip, and not an FDT: '
                             f'this image is not one to chain')
    else:
        image = kernel
    assert image[0x38:0x3c] == b'ARM\x64', 'Android kernel is not an arm64 Image'
    linux_image_size = struct.unpack_from('<Q', image, 0x10)[0]

    prog = bytearray(open(prog_path, 'rb').read())
    assert prog[0x38:0x3c] == b'ARM\x64', 'program has no arm64 header'
    assert len(prog) <= CHAIN_OFFSET, 'program too large'
    payload_off = CHAIN_OFFSET + len(pad(image, 16)) if payload else 0
    total = max(CHAIN_OFFSET + linux_image_size, payload_off + len(payload))
    struct.pack_into('<Q', prog, 0x10, (total + 0xfffff) & ~0xfffff)
    struct.pack_into('<Q', prog, 0x28, len(image))
    struct.pack_into('<Q', prog, 0x30, payload_off)
    blob = bytes(prog) + b'\0' * (CHAIN_OFFSET - len(prog)) + image
    if payload:
        blob = pad(blob, 16) + payload
    new_kernel = gzip.compress(blob, 9, mtime=0) + appended

    hdr = bytearray(d[:page])
    struct.pack_into('<I', hdr, 8, len(new_kernel))
    struct.pack_into('<I', hdr, 1648, len(dtb_section))
    sha = hashlib.sha1()
    for part in (new_kernel, ramdisk, second, rdo, dtb_section):
        sha.update(part)
        sha.update(struct.pack('<I', len(part)))
    hdr[576:608] = pad(sha.digest(), 32)

    img = bytes(hdr) + pad(new_kernel, page) + pad(ramdisk, page) + pad(second, page) + pad(rdo, page) + dtb_section
    boot_partition = max(BOOT_PARTITION, len(d))
    if len(img) > boot_partition:
        raise SystemExit(f'{out}: {len(img)} bytes, more than the {boot_partition} of the boot partition '
                         f'({len(img) - boot_partition} too many): the payload has to shrink')
    open(out, 'wb').write(img)
    print(f'{out}: {len(img)} bytes (program {len(prog)}, Image {len(image)}, payload {len(payload)}, '
          f'firmware {sum(len(b) for _, b in files)}, kernel gz {len(new_kernel)}, dtb section {len(dtb_section)})')


if __name__ == '__main__':
    main()
