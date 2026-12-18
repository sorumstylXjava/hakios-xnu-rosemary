/*
 * Stage E2 DMA glue: one physically contiguous buffer for the CONNAC WPDMA
 * rings (TX ring 3, TX ring 15, RX ring 0) and the packet area. Same alloc
 * pattern as the Mali pool (hakios.mtk6785_mali.cpp) and the second
 * framebuffer picture (MiniIOMobileFramebuffer.cpp).
 */
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <mach/vm_param.h>
#include <stdint.h>

static IOBufferMemoryDescriptor *gDma = NULL;

extern "C" int
hakios_mtk6785_wlan_dma_alloc(uint32_t size, uint64_t *pa_out, void **va_out)
{
	IOBufferMemoryDescriptor *memory;
	IOPhysicalAddress phys;
	IOByteCount length = 0;

	if (gDma != NULL || size == 0 || !pa_out || !va_out) {
		return -1;
	}
	memory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
	    kIODirectionInOut | kIOMemoryPhysicallyContiguous, (vm_size_t)size, PAGE_SIZE);
	if (memory == NULL) {
		return -1;
	}
	phys = memory->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
	if (phys == 0 || length < size) {
		memory->release();
		return -1;
	}
	void *va = memory->getBytesNoCopy(0, size);

	if (va == NULL) {
		memory->release();
		return -1;
	}
	gDma = memory;
	*pa_out = (uint64_t)phys;
	*va_out = va;
	return 0;
}

extern "C" void
hakios_mtk6785_wlan_dma_free(void)
{
	if (gDma != NULL) {
		gDma->release();
		gDma = NULL;
	}
}
