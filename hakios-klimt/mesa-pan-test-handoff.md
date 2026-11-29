# Mesa pan_test crash — handoff (2026-11-29, ~22:15)

## Goal
`hakios_pan_test` (Mesa main de38dab, panfrost+panthor, darwin-drm-mali shim)
must print `mali-mesa: ok=1` (64x64 render target filled on GPU, pixels verified).
Not reached yet: the test SIGSEGVs after `mali-mesa: flushed, fence signaled`.

## What works
- Full mali.c regression green in every Mesa boot (c1, c2, c4, h2c, h1d, h3, h4
  no_replay=1, irq, c6).
- `mali-uapi2: ok=1`: DEV_QUERY id=0xd8300015, VM bind/group/heap kr=0, 6 jobs good.
- Mesa runs on device: screen "Mali-G925-Immortalis MC12 (Panfrost)",
  `context up`, jobs submit, `flushed, fence signaled` — then crash on CPU access
  to a BO mapping whose pages have vanished.

## The bug (established facts)
1. Individual BO client mappings lose their pages mid-run: read of the first byte
   faults, ESR 0x92000007 (translation fault L3). Neighbouring mappings in the
   same dense VA row (16K pages, one page per small BO) stay alive.
2. Deaths are staggered, one BO at a time, and permanent. Order so far:
   bo8 dies in/just after the SYNCOBJ_WAIT (0xc3) at context creation (alive at
   wait entry, dead at next ioctl entry); bo14/bo15 die in the submit window
   (first seen dead at GROUP_GET_STATE 0x49); bo12/bo13 die between
   TIMELINE_SIGNAL (0xcc) and the next SYNCOBJ_CREATE.
3. A fresh IOConnectMapMemory64 of a dead type returns KERN_SUCCESS and the SAME
   VA; the new mapping is dead too. The driver (mesa11 kernel log) serves the
   descriptor alive with correct length (type 8: mem=0xfffffff6ad3a08b8,
   len=16384) on every remap. Descriptor valid — pages not provided.
4. First map of every BO is healthy (journal touch first+last page OK).

## Ruled out (with evidence)
- Repeat IOConnectMapMemory64 phantom (mesa3 hypothesis) — mesa4: the ORIGINAL,
  never-remapped mapping dies too.
- Shim munmap / Mesa munmap of BO ranges — shim drops BO munmaps; deaths persist.
- GEM_CLOSE / slot reuse — mesa5: zero close calls before the crash;
  mesa11: no CLOSE/FREEBO/RELEASEALL lines during the whole pan_test run.
- Mesa VM_BIND UNMAP ops — mesa9 full ioctl dump: 15 binds, all single-op MAP
  (obj_array = {u32 stride; u32 count; u64 objs}, op stride 48), no unmaps.
- Pageout/pager reclaim — mesa10: mlock() ret=0 on every BO, bo8 still died.
- Driver complete()/release() of the descriptor — mesa11: kernel-logged at all
  sites (BoardMali.cpp CREATE/MAP/CLOSE/FREEBO/RELEASEALL/CLIENT START);
  complete() never fires mid-run.
- syncOps/waitFences/attach/timelineFold, vmBind, groupSubmit — read in full;
  pure table/GPU-VM work, no descriptor lifecycle calls.
- Descriptor recipe asymmetry vs BoardGPU — BoardGPU.cpp create is identical:
  same inTaskWithOptions(NULL, kIODirectionInOut|kIOMemoryPageable|...), a
  passing kernel map that is released after zeroing, b->kernel = NULL.

## Open frontier
The XNU mapping layer under BoardMali: an IOBufferMemoryDescriptor that stays
valid (right length, retained, mappable) stops providing pages — to new mappings
and to the existing client mapping alike — at staggered times that track
waits/submits, not any driver call. Investigation continues from here.

## Current tree state (all uncommitted until this commit)
- components/metal/tools/mesa/darwin-drm-mali/darwin_drm_mali.c — diagnostic
  build: mmap/munmap journal + touches, type->addr map cache (repeat maps served
  from cache, BO munmaps dropped), close-forget on GEM_CLOSE, census probe with
  SIGSEGV/SIGBUS sigsetjmp recovery at every drmIoctl entry and at mmap entry,
  mali-ioctl argument dumps (VM_BIND ops, GROUP_SUBMIT queues, sync words),
  mlock after each fresh map, probe remap check on death.
  Backups alongside: .bak, .bak2 ... .bak7.
- drivers/iokit/BoardMali.cpp — IOLog instrumentation: mali-bo CLIENT START /
  CREATE / MAP (with getLength) / CLOSE / FREEBO / RELEASEALL. Backup .ibak.
- hakios-klimt/dumps/gpu/logs/mesa1..mesa11_ramoops.log — all boot logs.
  mesa9 = full bind stream; mesa10 = mlock + remap; mesa11 = kernel mali-bo log.
- Kernel in mesa11 image: sha 6e379b77 (BoardMali instrumentation only;
  userland = mesa10 ramdisk, binary 8181184 bytes).

## Build pipeline (learned the hard way)
- mk-mesa-panfrost.sh does NOT copy the binary into the tree:
  cp build/mesa-panfrost/hakios_pan_test build/klimt-uapi/tree/bin/hakios_pan_test
- Mesa-only rebuild: mk-mesa -> cp -> mkapfs -> mkpayload -> make_klimt_boot.
- Kernel rebuild: bash kernel/assemble.sh --update --discard <tree>, then
  env DARWIN_SDK=/home/sad/Desktop/sdks/iPhoneOS16.5.sdk make kernel;
  reuse the existing ramdisk_mesa.apfs when only the kernel changed.
- Identity: /tmp/identity.bin (4748 bytes, sha e95efad1...) extracted from the
  current payload via tools/image.py payload_entries().
