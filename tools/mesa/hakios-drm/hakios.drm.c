/*
 * The libdrm of xf86drm.h (see there): Linux's DRM requests to the kernel's GPU driver as calls
 * of its IOKit user client. A request's number (the low byte of the ioctl code) is the call's
 * selector, its structure goes in and comes back as it is; a buffer's memory is the client
 * memory of the type that is the buffer's handle.
 *
 * freedreno knows its device by a file descriptor. It gets one that means nothing (/dev/null):
 * there is one GPU and one connection to it in a process.
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <IOKit/IOKitLib.h>

#include "xf86drm.h"

#define HAKIOS_GPU_SERVICE     "HakiosGPU"     /* the Adreno's (msm/freedreno) */
#define HAKIOS_MALI_SERVICE    "HakiosMali"    /* the Mali's (panfrost) */
#define HAKIOS_GPU_SURFACE     0x7e            /* the request that is not Linux's */
#define HAKIOS_GPU_DESCRIBE    0xffffffffu     /* ... asked only what the buffer would be like */

static io_connect_t connection;
static int connection_fd = -1;
static const char *opened_driver = "msm";

int
drmOpenWithType(const char *name, const char *busid, int type)
{
	const char *service_name;
	io_service_t service;

	(void)busid;
	(void)type;
	if (strcmp(name, "msm") == 0) {
		service_name = HAKIOS_GPU_SERVICE;
		opened_driver = "msm";
	} else if (strcmp(name, "panfrost") == 0) {
		service_name = HAKIOS_MALI_SERVICE;
		opened_driver = "panfrost";
	} else {
		return -1;
	}
	if (connection_fd >= 0) {
		return dup(connection_fd);
	}
	service = IOServiceGetMatchingService(0, IOServiceMatching(service_name));
	if (service == 0) {
		return -1;
	}
	if (IOServiceOpen(service, mach_task_self(), 0, &connection) != 0) {
		IOObjectRelease(service);
		return -1;
	}
	IOObjectRelease(service);
	connection_fd = open("/dev/null", O_RDWR);
	return dup(connection_fd);
}

static int
call(unsigned number, void *data, size_t size)
{
	size_t returned = size;
	kern_return_t result = IOConnectCallStructMethod(connection, number, data, size, data, &returned);

	switch (result) {
	case 0:
		return 0;
	case kIOReturnNoMemory:
		return ENOMEM;
	case kIOReturnBadArgument:
		return EINVAL;
	case kIOReturnTimeout:
		return ETIMEDOUT;
	case kIOReturnBusy:
		return EBUSY;
	case kIOReturnNotFound:
		return ENOENT;
	case kIOReturnUnsupported:
		return ENOSYS;
	default:
		return EIO;
	}
}

int
drmIoctl(int fd, unsigned long request, void *arg)
{
	int error = call((unsigned)(request & 0xff), arg, IOCPARM_LEN(request));

	(void)fd;
	if (error != 0) {
		errno = error;
		return -1;
	}
	return 0;
}

int
drmCommandWrite(int fd, unsigned long index, const void *data, unsigned long size)
{
	(void)fd;
	return -call((unsigned)(DRM_COMMAND_BASE + index), (void *)(uintptr_t)data, size);
}

int
drmCommandWriteRead(int fd, unsigned long index, void *data, unsigned long size)
{
	(void)fd;
	return -call((unsigned)(DRM_COMMAND_BASE + index), data, size);
}

/*
 * The driver calls itself what Linux's is called, and is of the version whose interface it has.
 * msm: 1.7, buffers at addresses the kernel chooses and tells ("softpin"), nothing newer.
 * panfrost: 1.1 -- the version that has the requests this kernel answers. Anything from 1.3 on
 * makes Mesa ask for SYSTEM_TIMESTAMP(_FREQUENCY), which this kernel does not implement.
 */
drmVersionPtr
drmGetVersion(int fd)
{
	drmVersionPtr version = calloc(1, sizeof(*version));

	(void)fd;
	if (version != NULL) {
		version->version_major = 1;
		version->version_minor = strcmp(opened_driver, "panfrost") == 0 ? 1 : 7;
		version->name = strdup(opened_driver);
		version->name_len = (int)strlen(version->name);
		version->date = strdup("");
		version->desc = strdup(strcmp(opened_driver, "panfrost") == 0 ? "Mali on Darwin" : "Adreno on Darwin");
		version->desc_len = (int)strlen(version->desc);
	}
	return version;
}

void
drmFreeVersion(drmVersionPtr version)
{
	if (version != NULL) {
		free(version->name);
		free(version->date);
		free(version->desc);
		free(version);
	}
}

int
drmGetCap(int fd, uint64_t capability, uint64_t *value)
{
	(void)fd;
	(void)capability;
	*value = 0;
	return 0;
}

void *
hakios_drm_map(int fd, uint32_t handle, uint64_t size)
{
	mach_vm_address_t address = 0;
	mach_vm_size_t mapped = 0;

	(void)fd;
	(void)size;
	/*
	 * Linux gives freedreno its buffers write-combined, with no cache of this processor's between
	 * the program and the memory the GPU sees. So does the kernel's driver here: the memory is
	 * made that way, and this mapping is as the memory is.
	 */
	if (IOConnectMapMemory64(connection, handle, mach_task_self(), &address, &mapped, kIOMapAnywhere) != 0) {
		return (void *)-1;              /* mmap()'s MAP_FAILED */
	}
	return (void *)(uintptr_t)address;
}

void
hakios_drm_unmap(int fd, uint32_t handle, void *address)
{
	(void)fd;
	IOConnectUnmapMemory64(connection, handle, mach_task_self(), (mach_vm_address_t)(uintptr_t)address);
}

int
hakios_drm_surface(int fd, struct hakios_drm_surface *surface)
{
	int error;

	(void)fd;
	surface->handle = HAKIOS_GPU_DESCRIBE;
	error = call(HAKIOS_GPU_SURFACE, surface, sizeof(*surface));
	if (error != 0) {
		errno = error;
		return -1;
	}
	return 0;
}

/*
 * The size pan_kmod_bo_import() would get from lseek(fd, 0, SEEK_END) on Linux. The surface is
 * only described (kHakiosDescribe): no buffer is made here, and the one the import is about has
 * already been made by drmPrimeFDToHandle(), which the caller runs first.
 */
uint64_t
hakios_drm_surface_size(uint32_t surface)
{
	struct hakios_drm_surface request = { .surface = surface, .handle = HAKIOS_GPU_DESCRIBE };

	if (call(HAKIOS_GPU_SURFACE, &request, sizeof(request)) != 0) {
		return 0;
	}
	return request.size;
}

int
drmPrimeFDToHandle(int fd, int surface, uint32_t *handle)
{
	struct hakios_drm_surface request = { .surface = (uint32_t)surface };
	int error = call(HAKIOS_GPU_SURFACE, &request, sizeof(request));

	(void)fd;
	if (error != 0) {
		errno = error;
		return -1;
	}
	*handle = request.handle;
	return 0;
}

static int
none(void)
{
	errno = ENOSYS;
	return -1;
}

/* Linux's drmCloseBufferHandle(): the same request as the GEM_CLOSE ioctl. */
int
drmCloseBufferHandle(int fd, uint32_t handle)
{
	struct drm_gem_close close = { .handle = handle };

	(void)fd;
	return call(0x09, &close, sizeof(close)) == 0 ? 0 : -1;
}

/*
 * Synchronisation objects. The kernel's submit does not return until every job of the chain has
 * finished, so every fence here is already signalled: the objects are handles and nothing more.
 * Handing one to another driver as a file descriptor is not possible; that is the one part of
 * the interface that returns an error.
 */
static uint32_t next_syncobj = 1;

int
drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle)
{
	(void)fd;
	(void)flags;
	*handle = next_syncobj++;
	return 0;
}

int
drmSyncobjDestroy(int fd, uint32_t handle)
{
	(void)fd;
	(void)handle;
	return 0;
}

int
drmSyncobjReset(int fd, const uint32_t *handles, uint32_t count)
{
	(void)fd;
	(void)handles;
	(void)count;
	return 0;
}

int
drmSyncobjWait(int fd, const uint32_t *handles, unsigned count, int64_t timeout_nsec,
    unsigned flags, uint32_t *first_signaled)
{
	(void)fd;
	(void)handles;
	(void)timeout_nsec;
	(void)flags;
	if (first_signaled != NULL && count != 0) {
		*first_signaled = handles[0];
	}
	return 0;                               /* signalled: the submit was waited for */
}

int
drmSyncobjTimelineWait(int fd, const uint32_t *handles, const uint64_t *points, unsigned count,
    int64_t timeout_nsec, unsigned flags, uint32_t *first_signaled)
{
	(void)fd;
	(void)points;
	(void)timeout_nsec;
	(void)flags;
	if (first_signaled != NULL && count != 0) {
		*first_signaled = handles[0];
	}
	return 0;
}

int
drmSyncobjTransfer(int fd, uint32_t dst_handle, uint64_t dst_point, uint32_t src_handle,
    uint64_t src_point, uint32_t flags)
{
	(void)fd;
	(void)dst_handle;
	(void)dst_point;
	(void)src_handle;
	(void)src_point;
	(void)flags;
	return 0;
}

/* Buffers and fences as file descriptors, for handing them to other programs and drivers: none of that here. */
#define NONE(name, ...) int name(__VA_ARGS__) { return none(); }
NONE(drmPrimeHandleToFD, __attribute__((unused)) int fd, __attribute__((unused)) uint32_t handle,
    __attribute__((unused)) uint32_t flags, __attribute__((unused)) int *prime_fd)
NONE(drmSyncobjFDToHandle, __attribute__((unused)) int fd, __attribute__((unused)) int obj_fd,
    __attribute__((unused)) uint32_t *handle)
NONE(drmSyncobjHandleToFD, __attribute__((unused)) int fd, __attribute__((unused)) uint32_t handle,
    __attribute__((unused)) int *obj_fd)
NONE(drmSyncobjImportSyncFile, __attribute__((unused)) int fd, __attribute__((unused)) uint32_t handle,
    __attribute__((unused)) int sync_file_fd)
NONE(drmSyncobjExportSyncFile, __attribute__((unused)) int fd, __attribute__((unused)) uint32_t handle,
    __attribute__((unused)) int *sync_file_fd)
