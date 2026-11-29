/*
 * HakiosMali: how a program reaches the Mali GPU service (drivers/iokit/BoardMali.cpp).
 *
 * The service answers Linux's panthor DRM interface: every request of panthor_drm.h, and the DRM core
 * requests panthor's clients use (hakios_drm.h: GEM_CLOSE, the syncobjs), with the structures as they
 * are. A request is a call of the user client (IOConnectCallStructMethod) whose selector is the low
 * byte of the request's ioctl number; its structure goes in and comes back. Pointers inside a structure
 * (DEV_QUERY's pointer, the drm_panthor_obj_array arrays, syncobj handle arrays) are the caller's own
 * addresses, read and written by the service in the caller's task.
 *
 * What differs from Linux, each said where it is:
 *   - a buffer's mmap offset (BO_MMAP_OFFSET) is HAKIOS_MALI_MMAP_TYPE_SHIFT bits up from the client
 *     memory type to map with IOConnectMapMemory64 (the buffer's handle);
 *   - DRM_PANTHOR_USER_FLUSH_ID_MMIO_OFFSET maps a page of zeroes (type HAKIOS_MALI_FLUSH_ID_TYPE):
 *     latest_flush 0 asks for every cache to be flushed, which the kernel does after every job anyway;
 *   - a syncobj wait's timeout_nsec is relative, not an absolute CLOCK_MONOTONIC time;
 *   - no file descriptors: SYNCOBJ_HANDLE_TO_FD / FD_TO_HANDLE are refused.
 * The driver version this is: panthor 1.0 (darwin-drm says so in drmGetVersion).
 */
#ifndef HAKIOS_MALI_UAPI_H
#define HAKIOS_MALI_UAPI_H

#include "panthor_drm.h"

#define HAKIOS_MALI_SERVICE             "HakiosMali"
#define HAKIOS_MALI_MMAP_TYPE_SHIFT     12
#define HAKIOS_MALI_FLUSH_ID_TYPE       0x7fffffffu

/* Selectors: DRM_COMMAND_BASE + DRM_PANTHOR_*, and the core requests of hakios_drm.h */
#define HAKIOS_MALI_SEL(id)             (DRM_COMMAND_BASE + (id))

/* Not panthor's: an IOSurface as a buffer of this client (BoardGPU.cpp's request 0x7e, the same structure) */
#define HAKIOS_MALI_SURFACE             0x7e
#define HAKIOS_MALI_DESCRIBE            0xffffffffu
struct hakios_mali_surface {
	uint32_t surface;               /* in: the IOSurface's ID */
	uint32_t handle;                /* in: HAKIOS_MALI_DESCRIBE for its description only; else out: the BO handle */
	uint64_t size;                  /* out: the BO's size (page-rounded pixels) */
	uint32_t offset, rowBytes;      /* out: where the pixels start in the BO, and a row's length */
	uint32_t width, height, pixelFormat, planes;
};

#endif
