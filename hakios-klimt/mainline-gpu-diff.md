# Panthor (mainline-mt6991) vs our CSF driver: second CSG slot never gets endpoints

Scope: slot >= 1 EP_REQ echo (`CSG_OUT+0x14` status_endpoint_req) stays 0, EP_CURRENT (`+0x10`) stays 0, CS extract never moves. Slot 0 works.

Sides:
- Panthor tree: `/tmp/claude-1000/-home-sad--zeron-worktrees-hakios-warm-delta/876ed1e0-9359-4126-8c81-8b0012c90f99/scratchpad/mainline-mt6991/drivers/gpu/drm/panthor/` (abbrev `P/`), shallow clone of liudaoziwa/mainline-mt6991, read-only.
- Ours: `/home/sad/Desktop/hakios-multiclient/drivers/board/mali.c` (branch klimt-multiclient2, abbrev `M/`). The older `/home/sad/Desktop/hakios/drivers/board/mali.c` (branch klimt-gpu) is not the multi-slot code; not cited.

## Short answer

Panthor and ours request the same thing: full masks, `EP_REQ = 12/12/1`, distinct decreasing priority per slot, `EP_CFG` toggle together with `START` in one `CSG_REQ` write, no `EXCL` bits. Panthor never sets `CSG_EP_REQ_EXCL_*` (`P/panthor_fw.h:168-169` defines them, no caller). So endpoint over-subscription is not a structural difference: panthor does the same and FW arbitrates by priority.

The echo of 0 means FW did not latch slot 1's request. That points away from pure capacity and toward FW-side state the global/slot setup did not provide. The biggest gap is that our global init never enables idle detection, so slot 0 can never go idle and hand endpoints over.

## Ranked differences (most likely to cause slot >= 1 EP 0 first)

1. GLB_IDLE_EN and GLB_COUNTER_EN never set, idle timer never programmed (ours only).
   - P: `P/panthor_fw.c:1084-1085` `panthor_fw_update_reqs(glb_iface, req, GLB_IDLE_EN | GLB_COUNTER_EN, GLB_IDLE_EN | GLB_COUNTER_EN)`; `P/panthor_fw.c:1071` `idle_timer = conv(800us)`; `P/panthor_fw.h:216-217` (GLB_IDLE_EN=BIT(10), GLB_COUNTER_EN=BIT(7)).
   - M: `M/mali.c:902-930` `global_init_on_boot` writes req only through `CSF_GLB_REQ_CFG_MASK` (`M/mali.c:125` = 0x1000e: bits 1,2,3,16). No `<<10`, `<<7`, or `0x480` anywhere; no write to GLB+0x80 (idle_timer).
   - Effect: without IDLE_EN, FW never reports CSG_IDLE for slot 0 (`P/panthor_sched.c:1813-1816` is the host side that consumes it). Slot 0 holds 12/12/1 forever, so slot 1 (priority 14, `M/mali.c:2518-2522`) is never granted. Consistent with echo 0 and EP_CURRENT 0.
   - Fix: add `GLB_IDLE_EN|GLB_COUNTER_EN` to req (set-to-1 via toggle-free update, not XOR), and write idle_timer at GLB+0x80 = conv(800us).

2. Progress timer is 1000x smaller than panthor.
   - P: `P/panthor_fw.c:34` `PROGRESS_TIMEOUT_CYCLES = 5*500*1024*1024`, `:1070` `progress_timer = CYCLES >> 10` = 0x271000.
   - M: `M/mali.c:917` `glb_in[0x10/4] = 0x2710` (10000).
   - Effect: slot 0 (and slot 1 while waiting) trips CSG_PROGRESS_TIMER_EVENT (`P/panthor_fw.h:148`, handled `P/panthor_sched.c:1816-1817`) within ~1 s while blocked on EP. Likely the FW-side kill/timeout path interferes with a START that is still pending. Fix: match panthor value (`P/panthor_fw.c:1070`). Panthor's progress timer has no source bit; `GLB_TIMER_SOURCE_GPU_COUNTER` (`P/panthor_fw.h:243`) is set only by `P/panthor_fw.c:401,410` for its own conv helper when no arch timer exists.

3. Poweroff timer conversion.
   - P: `P/panthor_fw.c:1069` `conv(10000us)` via `P/panthor_fw.c:380-410` (arch timer rate, falls back to clock + counter source bit).
   - M: `M/mali.c:915` `glb_in[0x14/4] = 0x0013d620` (100 ms @ 13 MHz, hard-coded, no source bit).
   - Lower impact (affects idle power-off, not EP), but same family as 1 and 2.

4. CS_REQ START bit 12 set; panthor does not.
   - M: `M/mali.c:1535` and `M/mali.c:2508`, `M/mali.c:3506`: `0x1500 | 1` = bits 8, 10, 12, plus START.
   - P: `P/panthor_sched.c:1203-1207` sets only `CS_IDLE_SYNC_WAIT | CS_IDLE_EMPTY | CS_STATE_START` (mask `CS_STATE_MASK`). Bit 12 has no define in `P/panthor_fw.h:37-49` (CS_REQ bits 4, 8-11, 26-31 only).
   - Unknown effect on FW; deviation worth removing first if it is not a documented IDLE_ENABLE for this FW.

5. CSG iter_trace_config set to 3 (ours), panthor leaves 0.
   - M: `M/mali.c:2530` `csg_in_va + 0x54 = 3U /* CSG_UID */` (group 0 path uses 2 at `M/mali.c:1643`, 1 at `:3520`).
   - P: `P/panthor_fw.h:178` `iter_trace_config` is written nowhere in `P/panthor_sched.c:1416-1472`.
   - Tracing/debug register; may be harmless but is not in panthor's slot prog. Drop to match.

6. GLB_EVICTION_TIMER written and req bit 16 toggled (ours only).
   - M: `M/mali.c:125` (bit 16 in CFG mask), `M/mali.c:919-920` (0x90, 0x94).
   - P: no eviction timer; `P/panthor_fw.h:204` `GLB_REQ_MASK = GENMASK(10,0)`, so bit 16 is not a panthor request bit.
   - Probably FW-version-specific (mali-side). Not an EP cause on its own; keep in mind if FW version differs.

7. AS TRANSCFG INA field.
   - M: `M/mali.c:762` and `M/mali.c:4274` write `0x62000006` (INA=0).
   - P: `P/panthor_mmu.c:794-799` `transcfg = PTW_MEMATTR_WB | PTW_RA | ADRMODE_AARCH64_4K | INA_BITS(55 - va_bits)`, plus `PTW_SH_OS` if coherent. Defines `P/panthor_mmu_regs.h:52-62`. For 48-bit VA that is INA=7, i.e. 0x620001c6 (coherent).
   - Ours matches the rest (RA, WB, SH_OS, ADRMODE 6). INA differs. Does not affect slot admission, only top-byte ignore. Low.

8. ASN hash and L2_CONFIG not written (mt6991 glue missing).
   - P: `P/panthor_drv.c:1884-1891` `soc_data_mediatek_mt6991`: `asn_hash_enable = true`, `asn_hash = {0xb, 0xe, 0x0}`. Written at `P/panthor_gpu.c:76-86`: `GPU_ASN_HASH(i)` at `P/panthor_gpu_regs.h:109` (0x2C0 + 4n), then `GPU_L2_CONFIG |= BIT(24)` (`P/panthor_gpu_regs.h:60-61`), only if arch >= 11 (`P/panthor_gpu.c:76-77`).
   - M: grep for ASN, 0x2C0, 0x48/L2_CONFIG finds nothing. Our driver never writes them.
   - Changes L2 slice hashing by AS. Not an EP mechanism in panthor's code path. Medium-low, but it is the only mt6991-specific difference; match it if slot 1 still fails after 1-2.

9. Coherency protocol.
   - P: `P/panthor_gpu.c:62-63` writes `GPU_COHERENCY_PROTOCOL` (0x304) = `selected_coherency`; default NONE, ACE_LITE if coherent (`P/panthor_gpu.c:475-482`).
   - M: `M/mali.c:4111` writes 0 (ACE_LITE) with comment "preserve reset L2_CONFIG".
   - Only matters if DT is not coherent (panthor would pick NONE). Check dt. Low.

10. Priority value range.
   - P: `P/panthor_sched.c:95` `MAX_CSG_PRIO = 0xf`; `P/panthor_sched.c:2276`, `2283-2330` assigns `new_csg_prio--` from 0xf in descending group order.
   - M: `M/mali.c:2518-2522` `prio = 15 - c`. Same range and ordering. Not a cause.

## Checked and matching (no action)

- Global control: `core_en_mask`/`GLB_ALLOC_EN` = shader present, ALLOC_EN toggled after write. P: `P/panthor_fw.c:1066`, `:1085`; M: `M/mali.c:914` (0x18 = core_mask), `M/mali.c:921-922`. Panthor toggles ALLOC_EN, POWEROFF, PROGRESS in one req (`P/panthor_fw.c:1085-1087`); ours toggles only CFG_MASK bits 1,2,3,16 (`M/mali.c:910-911`) - bit 1/2/3 match.
- Global ack mask: P `P/panthor_fw.c:1074-1082` (ALLOC_EN|PING|PROGRESS|POWEROFF|IDLE_EN|IDLE). M `M/mali.c:126` 0x44810f1e includes bits 2,3,8,10,26 - covers the same set plus extras.
- CSG input layout: P `P/panthor_fw.h:137-178`: req 0x00, ack_irq_mask 0x04, doorbell 0x08, cs_irq_ack 0x0c, allow_compute 0x20 (u64), allow_fragment 0x28 (u64), allow_other 0x30, endpoint_req 0x34, endpoint_req2 0x38 (u64, only with 64-bit EP feature), suspend_buf 0x40, protm 0x48, config 0x50, iter_trace 0x54. M writes exactly these (`M/mali.c:2524-2536`, `2534`-`2536`).
- CSG output layout: P `P/panthor_fw.h:181-194`: ack 0x00, doorbell_ack 0x08, cs_irq_req 0x0c, status_endpoint_current 0x10, status_endpoint_req 0x14, status_state 0x18. M reads EP echo at 0x14 (`M/mali.c:2563`) and EP_CURRENT should be 0x10. Correct.
- CSG control block (group discovery): P `P/panthor_fw.h:127-135` features, input_va, output_va, suspend_size, protm_size, stream_num, stream_stride; streams at +0x40 (`P/panthor_fw.c:895-901`). M `M/mali.c:3252-3272` uses the same offsets; per-slot in/out come from gva+0x04/+0x08 (not hard-coded), so slot 1 addresses are discovered, not guessed.
- EP_REQ encoding: P `P/panthor_fw.h:165-172` COMPUTE [7:0], FRAGMENT [15:8], TILER [19:16], EXCL [21:20], PRIORITY [31:28]. M `M/mali.c:2522` builds the same layout; `(1U<<16)` = TILER 1.
- EP count math: P requests `group->max_compute_cores` etc. from userspace (`P/panthor_sched.c:1449-1451`), validated against `hweight(mask)` (`P/panthor_sched.c:3672-3674`). M `mali_api_cores` (`M/mali.c:2084-2095`) = popcount(mask & present), clamped to max. Equivalent. Summing 12+12 > 12 is normal for panthor too; FW arbitrates by priority.
- EP_CFG toggle ordering: P queues `CSG_STATE_START` and `ack ^ CSG_ENDPOINT_CONFIG` into one upd ctx (`P/panthor_sched.c:2376-2387`), single CSG_REQ write. M computes `csg_req = (ack & ~0x17) | ((ack & 0x10) ^ 0x10) | 1` (`M/mali.c:2550-2552`, same at `M/mali.c:1651`). Same semantics. Ours keeps ack bits 28-31 (events are mirrored/acked), which is also what panthor does via `panthor_fw_update_reqs(..., CSG_SYNC_UPDATE|CSG_IDLE|CSG_PROGRESS_TIMER_EVENT)` (`P/panthor_sched.c:1813-1815`).
- Doorbell: P rings GLB DB bit csg_id (`P/panthor_fw.c:1455` toggle + `P/panthor_sched.c:1643`); M `csf_glb_db_toggle` (`M/mali.c:1484-1489`) same bit, only that bit. OK.
- CS config: P `P/panthor_sched.c:1199-1200` `CS_CONFIG_PRIORITY | CS_CONFIG_DOORBELL`, `ack_irq_mask = ~0` (`:1201`). M `M/mali.c:1529` `(db_nr<<8)`, `:1533` ack mask 0xffffffff. Same.
- Per-slot AS: P uses `panthor_vm_as(group->vm)` (`P/panthor_sched.c:1455`). M `M/mali.c:2531` config = c+1 and per-slot `mali_vm_init(...,c+1)` (`M/mali.c:1841`) + `mali_vm_enable` (`M/mali.c:2445`). AS2+ are programmed per slot, so "AS not set up for AS2" is not the cause.
- Suspend and protm buffers: P `P/panthor_sched.c:1458-1462`; M `M/mali.c:2532-2535`. Same registers, same order (suspend before protm).
- Priority sync on echo: P reads back EP_REQ into `csg_slot->priority` (`P/panthor_sched.c:1256-1262`). M reads back the input word (`M/mali.c:2538`) - verifies write visibility, good.

## Ordering in our group create vs panthor csg_slot_prog

Panthor (`P/panthor_sched.c:1416-1472`, then queue at `:2376-2387`):
1. allow_compute/fragment/other, EP_REQ (incl. priority)
2. config (AS), suspend_buf, protm_suspend_buf
3. ack_irq_mask = ~0
4. cs_slot_prog for each queue (`P/panthor_sched.c:1441`), ring/user IO/CS_CONFIG/ack mask, CS_REQ START+IDLE_SYNC_WAIT+EMPTY
5. CSG_REQ = START | EP_CFG toggle (one write), GLB DB ring

Ours (`M/mali.c:2524-2553` + CS start at `M/mali.c:2503-2508`):
1. allow_c/allow_f (`:2524-2526`), allow_other (`:2530`), EP_REQ (`:2529`), CSG_UID/iter (`:2530`), AS (`:2531`), suspend (`:2532-2533`), protm (`:2534-2535`), ack mask (`:2536`) - same content, order equivalent
2. CS programming and CS_REQ START (`:2503-2508`) - before the CSG START (panthor does CS after CSG prog but before START too)
3. CSG_REQ = START | EP toggle (`:2550-2552`) then GLB DB via `csf_g0_ring_cs` (`:2553`)

Order is equivalent. The difference is in global state (items 1-2), not in slot programming.

## Things to test next (cheap, on device)

- Read GLB_REQ bits 7 and 10 after global init. Expect 0 in ours. Set them and retry slot 1.
- Set progress_timer = 0x271000 and idle_timer = conv(800us). Retry slot 1 before anything else.
- Remove CS_REQ bit 12 from the START writes (`M/mali.c:1535`, `2508`, `3506`).
- Do not change EP_REQ to EXCL or lower counts yet; panthor does not do that, and the echo of 0 happens before any arbitration.

## Notes on sources

- Panthor tree and our multiclient driver were read only. No scripts run, no builds.
- Ours `hakios/drivers/board/mali.c` (klimt-gpu) not compared; it predates the multi-slot code.
- FW side (what the MCU does with an EP_CFG toggle when idle is off) is inferred from panthor's use of IDLE_EN and the ack semantics, not from FW source.
