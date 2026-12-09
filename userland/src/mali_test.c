/*
 * mali_test: the Mali-G76's IOKit service (HakiosMali) asked from user space, before any Mesa:
 * every parameter panfrost would ask for, a buffer made / mapped / written / read back, its GPU
 * address, and a thousand buffers made and given back. No jobs are submitted here (M0b does that).
 *
 * The requests and their structures are Linux's drm_panfrost_* (include/uapi/drm/panfrost_drm.h),
 * as mtk/mt6785/drivers/gpu/hakios.mtk6785_mali.cpp implements them: the request number is the
 * selector of the user client's external method, the structure goes in and comes back.
 *
 * Run by the job com.hakios.demo (rc.jobs.mali); its standard output is /dev/console, which the
 * kernel's log keeps. It also writes every line through kern.hakios.say, so the same text is in
 * the log even when the console is busy.
 */
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

/* Linux's include/uapi/drm/panfrost_drm.h and drm.h: the numbers and structures. */
#define kDrmGemClose            0x09
#define kPanfrostSubmit         0x40
#define kPanfrostWaitBO         0x41
#define kPanfrostCreateBO       0x42
#define kPanfrostMmapBO         0x43
#define kPanfrostGetParam       0x44
#define kPanfrostGetBOOffset    0x45
#define kPanfrostMadvise        0x48

struct drm_gem_close {
	uint32_t handle, pad;
};

struct drm_panfrost_create_bo {
	uint32_t size, flags, handle, pad;
	uint64_t offset;
};

struct drm_panfrost_mmap_bo {
	uint32_t handle, flags;
	uint64_t offset;
};

struct drm_panfrost_submit {
	uint64_t jc, in_syncs;
	uint32_t in_sync_count, out_sync;
	uint64_t bo_handles;
	uint32_t bo_handle_count, requirements;
};

struct drm_panfrost_wait_bo {
	uint32_t handle, pad;
	int64_t timeout_ns;
};

struct drm_panfrost_get_param {
	uint32_t param, pad;
	uint64_t value;
};

struct drm_panfrost_get_bo_offset {
	uint32_t handle, pad;
	uint64_t offset;
};

struct drm_panfrost_madvise {
	uint32_t handle, madv, retained;
};

static void
say(const char *format, ...)
{
	char line[512];
	va_list ap;
	size_t length;

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	length = strlen(line);
	if (length != 0 && line[length - 1] == '\n') {
		length--;
	}
	sysctlbyname("kern.hakios.say", NULL, NULL, line, length);
	fputs(line, stdout);
	fputc('\n', stdout);
	fflush(stdout);
}

static int
call(io_connect_t connection, uint32_t selector, void *data, size_t size)
{
	size_t returned = size;

	return (int)IOConnectCallStructMethod(connection, selector, data, size, data, &returned);
}

int
main(void)
{
	io_service_t service;
	io_connect_t connection;
	uint32_t failures = 0;
	int kr;

	say("mali_test: asking for the HakiosMali service");
	service = IOServiceGetMatchingService(0, IOServiceMatching("HakiosMali"));
	if (service == 0) {
		say("mali_test: no HakiosMali service (is the kernel up with mali=1?)");
		return 1;
	}
	kr = IOServiceOpen(service, mach_task_self(), 0, &connection);
	IOObjectRelease(service);
	if (kr != 0) {
		say("mali_test: IOServiceOpen: %#x", kr);
		return 1;
	}
	say("mali_test: a client opened the GPU");

	/* ---- every parameter panfrost asks for ---------------------------------------------------- */
	for (uint32_t id = 0; id <= 47; id++) {
		struct drm_panfrost_get_param param;

		memset(&param, 0, sizeof(param));
		param.param = id;
		kr = call(connection, kPanfrostGetParam, &param, sizeof(param));
		if (kr == 0) {
			say("mali_test: param %2u = %#llx", id, (unsigned long long)param.value);
		} else if (id > 40) {
			/* the kernel implements 0..40; the rest must be refused cleanly */
			say("mali_test: param %2u: not implemented (%#x), as expected", id, kr);
		} else {
			say("mali_test: param %2u: error %#x", id, kr);
			failures++;
		}
	}
	{
		struct drm_panfrost_get_param param;

		memset(&param, 0, sizeof(param));
		param.param = 999;
		kr = call(connection, kPanfrostGetParam, &param, sizeof(param));
		say("mali_test: param 999 (on purpose): %s (%#x)", kr != 0 ? "refused, as it should be" : "ACCEPTED",
		    kr);
		if (kr == 0) {
			failures++;
		}
	}

	/* ---- a buffer: made, mapped, written, read back -------------------------------------------- */
	{
		struct drm_panfrost_create_bo create;
		struct drm_panfrost_get_bo_offset where;
		struct drm_gem_close close;
		mach_vm_address_t address = 0;
		mach_vm_size_t size = 0;
		uint8_t *pixels;
		uint32_t mismatches = 0;

		memset(&create, 0, sizeof(create));
		create.size = 16384;
		kr = call(connection, kPanfrostCreateBO, &create, sizeof(create));
		say("mali_test: create 16384 bytes: %s (%#x), handle %u, gpu address %#llx",
		    kr == 0 ? "made" : "FAILED", kr, create.handle, (unsigned long long)create.offset);
		if (kr != 0) {
			failures++;
		} else {
			memset(&where, 0, sizeof(where));
			where.handle = create.handle;
			kr = call(connection, kPanfrostGetBOOffset, &where, sizeof(where));
			say("mali_test: get offset: %s (%#x), %#llx%s", kr == 0 ? "answered" : "FAILED", kr,
			    (unsigned long long)where.offset,
			    kr == 0 && where.offset == create.offset ? " (the same as create's)" : "");
			if (kr != 0 || where.offset != create.offset) {
				failures++;
			}
			kr = IOConnectMapMemory64(connection, create.handle, mach_task_self(), &address, &size,
			    kIOMapAnywhere);
			say("mali_test: map handle %u: %s (%#x), %llu bytes at %#llx", create.handle,
			    kr == 0 ? "mapped" : "FAILED", kr, (unsigned long long)size,
			    (unsigned long long)address);
			if (kr != 0) {
				failures++;
			} else {
				pixels = (uint8_t *)(uintptr_t)address;
				for (size_t i = 0; i < size; i++) {
					pixels[i] = (uint8_t)((i * 31 + (i >> 8)) & 0xff);
				}
				__asm__ volatile("dsb sy" ::: "memory");
				for (size_t i = 0; i < size; i++) {
					if (pixels[i] != (uint8_t)((i * 31 + (i >> 8)) & 0xff)) {
						mismatches++;
					}
				}
				say("mali_test: pattern written and read back: %u bytes differ%s", mismatches,
				    mismatches == 0 ? " (identical)" : "");
				if (mismatches != 0) {
					failures++;
				}

				/* ---- M0b: one WRITE_VALUE job, the smallest the kernel itself runs -------------- */
				{
					uint32_t *job = (uint32_t *)pixels;
					uint32_t handles[1] = { create.handle };
					struct drm_panfrost_submit submit;
					struct drm_panfrost_wait_bo wait;
					uint32_t value;

					memset(pixels, 0, 0x1000);
					job[4] = (2u << 1) | 1u | (1u << 16);   /* write value; 64-bit; job index 1 */
					job[8] = (uint32_t)(create.offset + 0x800);
					job[9] = (uint32_t)((create.offset + 0x800) >> 32);
					job[10] = 6;                            /* a 32-bit immediate */
					job[12] = 0xc0ffee01u;
					__asm__ volatile("dsb sy" ::: "memory");
					memset(&submit, 0, sizeof(submit));
					submit.jc = create.offset;
					submit.bo_handles = (uint64_t)(uintptr_t)handles;
					submit.bo_handle_count = 1;
					kr = call(connection, kPanfrostSubmit, &submit, sizeof(submit));
					say("mali_test: submit one write-value job: %s (%#x), job %llu",
					    kr == 0 ? "queued" : "FAILED", kr, (unsigned long long)submit.jc);
					if (kr != 0 || submit.jc == 0) {
						failures++;
					} else {
						memset(&wait, 0, sizeof(wait));
						wait.handle = create.handle;
						wait.timeout_ns = 1000000000;
						kr = call(connection, kPanfrostWaitBO, &wait, sizeof(wait));
						say("mali_test: wait for it: %s (%#x)", kr == 0 ? "done" : "TIMED OUT", kr);
						if (kr != 0) {
							failures++;
						}
						value = ((volatile uint32_t *)pixels)[0x800 / 4];
						say("mali_test: the job wrote %#x%s", value,
						    value == 0xc0ffee01u ? " -- the GPU ran it" : " -- NOT WRITTEN");
						if (value != 0xc0ffee01u) {
							failures++;
						}
					}
				}
				IOConnectUnmapMemory64(connection, create.handle, mach_task_self(), address);
			}
			memset(&close, 0, sizeof(close));
			close.handle = create.handle;
			kr = call(connection, kDrmGemClose, &close, sizeof(close));
			say("mali_test: close handle %u: %s (%#x)", create.handle, kr == 0 ? "given back" : "FAILED", kr);
			if (kr != 0) {
				failures++;
			}
			kr = call(connection, kDrmGemClose, &close, sizeof(close));
			say("mali_test: close it again: %s (%#x)", kr != 0 ? "refused, as it should be" : "ACCEPTED", kr);
			if (kr == 0) {
				failures++;
			}
		}
	}

	/* ---- a thousand buffers, made and given back ----------------------------------------------- */
	{
		uint32_t made = 0, not_made = 0, not_closed = 0;

		for (uint32_t i = 0; i < 1000; i++) {
			struct drm_panfrost_create_bo create;
			struct drm_gem_close close;

			memset(&create, 0, sizeof(create));
			create.size = 4096;
			if (call(connection, kPanfrostCreateBO, &create, sizeof(create)) != 0 || create.handle == 0) {
				not_made++;
				continue;
			}
			made++;
			memset(&close, 0, sizeof(close));
			close.handle = create.handle;
			if (call(connection, kDrmGemClose, &close, sizeof(close)) != 0) {
				not_closed++;
			}
		}
		say("mali_test: 1000 buffers: %u made, %u not made, %u not given back", made, not_made, not_closed);
		if (not_made != 0 || not_closed != 0) {
			failures++;
		}
	}

	IOServiceClose(connection);
	say("mali_test: done, %u failures", failures);
	/*
	 * Stay alive so that the loader's watcher (XNU_WATCH_SECONDS) can save this run's log to
	 * ramoops and return to Android: init runs the commands of etc/rc one at a time and halts
	 * the machine as soon as the last one is done.
	 */
	sleep(90);
	return failures != 0;
}
