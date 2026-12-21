# klimt: root from /dev/ufs_xnusys instead of md0

Read-only research. No edits, no builds. Evidence paths: `K/` = /home/sad/Desktop/hakios, `X/` = /home/sad/Desktop/xnu-12377-hakios (the XNU tree the patches apply to).

## 1. How the Qualcomm phones mount root from UFS

There is no `rd=ufs_*` or `rootdev=ufs_*` boot-arg in use anywhere in the repo (grep of `rd=ufs`, `rd=uuid`, `rootdev=` finds nothing).

The phone path is not a direct UFS root. It is a two-stage root:

- Stage 1, RAM: the kernel's root is a small RAM disk `rd=md0`, the resident `flashboot.apfs` (K/userland/userland/build.sh:775-849). Its first container is the boot volume, 20 MB; `CRYPTEXES=flash` drops the cryptexes from RAM.
- Stage 2, flash: `/sbin/launchd` (stage0) runs init, which with boot-arg `root_apfs=DEV` mounts `/dev/DEV` (the Darwin APFS container on flash) on `/flash`, binds jobs and apps into it, then calls `kern.hakios_switch_root` (K/init/init.c:42-50 design comment, 186-220 `flash_root`, 213 and 279 the switch sysctl call).
- The sysctl itself: K/drivers/board/apfs_check.c:1980-2024 (`vfs_switch_root`, process 1, once).
- Dispatch: K/init/init.c:2162-2166 (`boot_arg("root_apfs")` then `flash_root`). `boot_arg()` reads `kern.bootargs` (init.c:66).
- Cryptexes: `mount_cryptex()` (init.c:152-175) tries `/dev/md0,c=N` first, then `DEV,c=N` (containers 1 and 2 of the flash device). Mounts go on `/private/preboot/Cryptexes/{OS,App}`.
- Mount of the flash volume: `apfs_volume_mount()` (K/drivers/board/apfs_check.c:2040-2070) is the non-root variant (`apfs_volume=`, read only, default `/System/Volumes/Darwin`). The root variant is `flash_root` in init.

Kernel side, the root-selection path that a block device would need:

- `bsd_init`: `setconf()` (X/bsd/kern/bsd_init.c:890-891) then `vfs_mountroot()` (896-897). These run BEFORE `devfs_kernel_mount` (1004-1005) and `hakios_drivers_init()` (1006). So `/dev` and every UFS start are not there yet at root-mount time.
- `setconf()` (X/bsd/kern/bsd_init.c:1138-1143): `rootdev` comes from `IOFindBSDRoot()`. On failure it falls back to `makedev(6,0)` ("sd0a", same file).
- `IOFindBSDRoot()` (X/iokit/bsddev/IOKitBSDInit.cpp:679): `rd=` or `rootdev=` boot-arg (737-738). Non-md names are matched with `IOBSDNameMatching` (888) against IOMedia nubs (`kIOBSDMajorKey`/`Minor`, ~985). An `md` name uses `mdevlookup` (K/kernel/patches/0003 region, X 782-835).
- `IOMedia` is absent in this kernel: K/kernel/patches/0003-iokit.patch (~73-83) makes the IOMedia lookup a no-op. So a UFS root has NO way to be picked by IOKit today.
- `vfs_mountroot()` (X/bsd/vfs/vfs_subr.c:1203) does `bdevvp(rootdev)` then calls each `vfc_mountroot`. The APFS one is `apfs_mountroot` (K/fs/apfs/apfs_vfsops.c:1210-1217, registered by K/kernel/patches/0007-vfs.patch ~304/355). It reads `apfs_root_c` / `apfs_root_v` (default container 0, first volume).

## 2. Layout facts (what exists today)

- klimt xnusys: GPT partition on LUN 2 named `xnusys`, 4 KiB LBAs (K/hakios-klimt/klimt_ufs.c:16-21, 530-545). The shim loads it whole into RAM at `system_pa` as md0 (K/hakios-klimt/klimt_display.c:555-600; load call ~585-590; `RAMDisk` entry in /chosen memory-map 694-702; `rd=md0` in args at 802).
- /chosen `hakios,ufs-klimt` (K/hakios-klimt/klimt_display.c:643-649). The kernel reads it in `ufs_klimt_init()` (K/drivers/board/ufs.c:1833-1861). The array is `uint64_t v[7]` (ufs.c:1838), size check `sizeof(v)` (1845), field checks (1850). NOTE: the comments at ufs.c:1753-1754 and 1838 say "six u64" and the code uses seven; fix the comment. Field order: controller, DMA window, LUN, LBA size, partition first LBA, partition blocks, image (NXSB) blocks.
- Read fence = partition; write fence (ufs_write=1) = image blocks rounded up to 256, +256 guard, to the partition end (ufs.c:1862-1872). Write fence ignores anything past the image, so extra containers placed after the image would be overwritten by writes.
- `ufs_klimt_init` is started from `hakios_ufs_init` (ufs.c:1943) through `hakios_drivers_init()` (K/drivers/board/drivers.c:79), which runs AFTER the root mount (see section 1). Its devnodes `ufs_xnusys` / `rufs_xnusys` / `ufs_darwin` / `rufs_darwin` are made at ufs.c:1904-1941 with `devfs_make_node`, which needs devfs mounted.
- Container walk: `apfs_mount_common` (K/fs/apfs/apfs_vfsops.c:994) scans containers back to back on the device (1040-1070, "container %u: %llu blocks ... do not fit"); `,c=N` picks container N (1266-1267). So a device can carry several containers back to back, which is what `flashboot.apfs` and the phone's darwin partition rely on.
- Phone darwin partition: system part = blocks 0..SYSTEM_END-1 (K/darwin/tools/darwin-write.py:51, SYSTEM_END = 2042368 x 4 KiB, about 7.8 GiB). Kernel's writable tail starts at UFS_WRITE_FIRST, past "the Darwin volume and both cryptexes" (K/Documentation/boot-args.md:443). So on phones the cryptexes are real containers on the flash device.
- var_store: `DEVICE` = `/dev/rufs_darwin` (K/init/var_store.c:65). Layout by device size: a 4 GiB device = klimt xnusys (var_store.c:1837-1838).
- `apfs_volume=` (non-root) is K/drivers/board/apfs_check.c:2033-2070.

## 3. What changes for klimt

- The shim no longer needs to load the 2 GiB image. It only needs the UFS controller up and /chosen (`klimt_ufs_load_xnusys` at klimt_display.c ~587 goes away). Saves about 4.1 s of read at 525 MB/s (2 GiB / 525 MB/s) and 2 GiB of RAM. Random-read cost of APFS metadata through UFS is NOT measured; the kernel self-test (ufs.c ~1800-1830) only reads sequentially. Measure.
- Order: UFS must be up before `vfs_mountroot`. That is not the case today (section 1). Two ways out (choose one):
  - A (recommended, phone-proven): keep a RAM root for the boot (`rd=md0`, boot volume only, about 20 MB) and switch to the xnusys volume from init with `root_apfs=ufs_xnusys`. UFS comes up in `hakios_drivers_init` before init runs (init is userspace, after bsd_init). No kernel root-selection change. Needs the xnusys partition to carry the OS and App cryptex containers after the Darwin container (phone layout, `CRYPTEXES=flash`), and the write fence moved past them (ufs.c:1862-1872 uses only container 0's blocks).
  - B (kernel-only, no RAM root): add a `rootdev=ufs_xnusys` case in `setconf()`/`IOFindBSDRoot()` that returns `makedev(ufs_bmajor, 0)` and starts UFS before `vfs_mountroot` (move or duplicate the `hakios_ufs_init` call before bsd_init.c:890). Needs a new `ufs_root_dev()` export, a fix for devfs nodes made before devfs exists (they are `(void)`-ignored today), and drops `rd=md0`, which changes launchd's restore mode (see 4.1). Riskier: touches bsd_init and IOKit.
- /chosen: no change needed for A. The 7-u64 property already gives the partition range (`v[4]`, `v[5]`) and the image range (`v[6]`). A needs one more datum: the container layout (or a derived total), which the kernel can read as NXSB chain from the device.

## 4. Risks

1. Root is read only (APFS mount MNT_RDONLY; the 0007 comment says so). /private/var must be writable: init covers it with a memory filesystem (init.c:52-58 design comment, "before /private/var is covered") and var_store persists to `/dev/rufs_darwin` (var_store.c:65), the tail past the write fence. The write fence must stay past every container (see A).
2. launchd and `rd=md0`: K/init/init.c:122-141 says the RAM-disk boot-args are kept on purpose because launchd reads `rd=md0` to skip the device's boot tasks. K/kernel/patches/0006-bsd-process.patch (~1219-1224) makes launchd take `rd=md0` for the restore environment. Option B drops `rd=md0`: launchd would run normal boot tasks (keybagd --init etc.). Keep `rd=md0` (option A) unless tested.
3. Boot time: switch-root adds mounts (APFS mount of xnusys + two cryptex mounts + bindings). Measure against 4.1 s saved.
4. UFS failure: today `klimt_display.c` fatals if bringup or load fails (~590). In A, a UFS failure means init finds no `/dev/ufs_xnusys` and `root_apfs` fails with FAIL lines, the switch never runs, and the boot sits in the RAM root. Keep a RAM fallback: shim flag or a boot-count marker in ramoops/NVRAM; if the previous boot did not reach the marker, load the full image into md0 as today.
5. Cryptex containers appended to xnusys shift the write fence (ufs.c:1862-1872) and may collide with var_store's 4 GiB layout (var_store.c:1837-1838). Recompute the fence from the whole container chain.
6. The image's /sbin/launchd: init's branch on `/flash/sbin/launchd.darwin` (init.c:209) decides "our system image" vs "Apple's". Check which one xnusys carries; the wrong branch skips needed bindings.
7. `hakios_switch_root` is once per boot and process 1 only (apfs_check.c:2002-2005). Fine for one switch; any retry needs a reboot.

## 5. Minimal steps (each is one boot)

Baseline (today): `rd=md0 ... ufs_klimt=1 ufs_write=1`. Shim loads 2 GiB into md0.

S1. Image (no boot yet): build a klimt xnusys v2 = [Darwin container][OS cryptex container][App container], by the same rules as `CRYPTEXES=flash` (K/userland/userland/build.sh:775-849) and the darwin-write layout. Check it with the APFS check tool (`check-image.sh`). Nothing booted yet.
S2. Boot A, unchanged shim except: load only a boot image (about 20 MB) into md0 instead of the 2 GiB system image; add `root_apfs=ufs_xnusys`. Expect in init: "mount the Darwin volume read only" ok, "the Darwin volume is the root" ok, cryptex lines ok. Boot args:
   `-v rd=md0 root_apfs=ufs_xnusys ufs_klimt=1 ufs_write=1 <rest of today's args>`
   (keep `cs_enforcement_disable=1 amfi_get_out_of_my_way=1 ipc_legacy=1` etc. unchanged)
S3. Same boot, check: `mount` shows `/` on `apfs` from `ufs_xnusys`, read only; `kern.bootargs`; `sysctl kern.hakios_switch_root` = 1; shared cache from `/private/preboot/Cryptexes/OS`.
S4. Add the shim fallback flag (default RAM, opt-in device root) and the boot-count marker. Boot, confirm both branches.
S5. Kernel: write fence past all containers (ufs.c:1862-1872), `ufs_write=1` boot. Confirm var_store writes survive a reboot (var_store.c:65, 1837).
S6. Drop the 2 GiB load from the default path; measure boot time vs baseline. Keep the RAM image only behind the fallback flag.
S7. (Option B only, not needed for A) `rootdev=ufs_xnusys` kernel root; bsd_init reorder; test launchd's restore mode with and without `rd=md0`.

## 6. Open questions to answer before S2

- Does xnusys today carry `/sbin/launchd` as Apple's or ours (init.c:209 branch)?
- Does xnusys have room after the Darwin container for OS and App (about 1 GB and 10 MB per the build.sh comments, flashboot.os.apfs)? The 4 GiB partition minus 2 GiB image leaves about 2 GiB; the cryptex sizes and the fence need checking.
- Random-read rate of APFS metadata through `ufshc_read` (not the sequential self-test).
