# 00. Mali-G925 (`klimt` / MT6991): RE ядра, Multi-Client, 12-Core `ep_req` и GPUEB DVFS

Сводный комплект отчётов по реверс-инжинирингу стоковых модулей ядра MT6991 (`mali_kbase_mt6991_r49.ko`, `mtk_gpufreq_mt6991.ko`, `mtk_gpufreq_wrapper.ko`, `mtk_gpueb.ko`), прошивки CSF (`mali_csffw.bin`), live-дампов с устройства `SERIAL` (`/proc/gpufreqv2/*`, DT, sysfs) и сравнению с `hakios/drivers/board/mali.c` + `hakios-multiclient` (ветка `klimt-multiclient2`).

---

## Навигация по отчётам

1. **[01-ep-req-12cores-rca.md](./01-ep-req-12cores-rca.md)** — RCA `mali: api group ep_req not taken (wrote 0x10c0c, fw 0x10101)` и `TIMEOUT phase2_status_update`:
   - Доказательство, что все **12 ядер (`0xee0077`) реально работают** (`shaders=0xee0077`, `cyc=1419–1425 MHz`).
   - Дизассемблирование `mali_csffw.bin` (`0x804e6a` и `0x800122..0x800212`): почему `csg_out + 0x14` (`STATUS_EP_REQ`) НЕ обновляется при `START`, почему он пишет `compute & 0xf` в `[19:16]` и обнуляет `[31:28]` (приоритет), давая `0xc0c0c` вместо `0xe0010c0c`, и откуда взялся остаток `0x10101` (`hakios_mali_group_create` не терминировал `state == 2`).
   - Почему `v11_phase2_suspend` ловит `TIMEOUT phase2_status_update` (`0x803d40` при sleep/suspend + XOR от `csg_in` вместо `~csg_ack & 0x20`, как в `kbase_csf_csg_update_status` @ `.text:0x898c4`).

2. **[02-multiclient-csg-r49-re.md](./02-multiclient-csg-r49-re.md)** — Сравнение `mali_kbase_mt6991_r49.ko` / `mali_csffw.bin` с `hakios-multiclient` и `mainline-gpu-diff.md`:
   - Что уже пофикшено в `hakios-multiclient` (`GLB_IDLE_EN`, `GLB_COUNTER_EN`, `idle_timer`, `progress_timer = 0x271000`, `ASN_HASH = {0xb, 0xe, 0x0}`, `L2_CONFIG |= BIT(24)`, `COHERENCY = 0`, `AS_TRANSCFG = 0x62000006` — полностью подтверждено в `kbase_mmu_get_as_setup` @ `.text:0x527d8`).
   - Важное отличие от `mainline-gpu-diff.md`: в стоковом r49 (`program_cs` @ `.text:0x7b0d4`) **`CS_REQ` ставит `0x1500` (включая бит 12)**!
   - Как устроен планировщик `mali_kbase` (`kbase_csf_scheduler_kthread`, 8 слотов CSG, `AS1..AS15` в `kbase_ctx_sched_retain_ctx` @ `.text:0x20d9c`) vs `mali_sched_run` в `hakios-multiclient`.

3. **[03-boardmali-v2-architecture.md](./03-boardmali-v2-architecture.md)** — Целевая архитектура `BoardMali.cpp` + `mali.c` v2 для многопроцессного Metal (`backboardd` + `SpringBoard` + iOS apps):
   - Разделение `Client (32+)` -> `AS[1..15]` (LRU мультиплексор) -> `CSG[0..7]` (`grp_num = 8`) с event-driven пробуждением по `CSG_IDLE` / `JOB` IRQ.
   - Декомпозиция `gMaliLock` -> `client->fLock` + короткий `gSchedLock` + `gIrqSpinLock` (без удержания лока во время `sleep_us`).
   - Безопасный cross-process `MiniIOSurface` (кэш-когерентность по surface-seed + удержание жизни до завершения fence) и атомарный teardown (`TERMINATE` -> `AS_DISABLE` -> `pgd free` -> `BO release`) без page fault'ов и утечек.

4. **[04-gpueb-dvfs-re.md](./04-gpueb-dvfs-re.md)** — Reverse-Engineering GPUEB DVFS (`mtk_gpufreq_mt6991.ko`, `mtk_gpufreq_wrapper.ko`, `mtk_gpueb.ko`):
   - Полная расшифровка `pll=(338000,338000,338000)kHz cyc=1425MHz target=832MHz ok=0`: `DUAL_COMMIT(30, 30)` **сработал**, но на MT6991 Segment 3 у **`GPUTOP` индексы `[07..30]` зажаты на `1430 MHz` (`1425 MHz` по `cyc`!)**, а `832 MHz` на idx 30 — это частота **`GPUSTACK`** (`GPUTOP = 832 MHz` это idx `43`).
   - Протокол `gpufreq_ipi_to_gpueb` (`cmd 0..17`), карта общей памяти `gpufreq_shared_status` (`0xfc810000`, смещения `+0x04..+0xc0`) и объяснение, почему `MFG_PLL_CON1` (`0x4b81000c`) показывает `338 MHz` при `HBVCFreq: On / DVFSMode: HW_LOOP` (истинную частоту дают `shared_status` и аппаратный Fmeter `0x4b810040/+0x44`).

---

## Сохранённые артефакты анализа (live-дампы и дизассемблирование)

Все вспомогательные дампы и `.asm` файлы сохранены в `hakios-klimt/dumps/gpu/live/`:
- Live телефон `SERIAL`: `proc_gpufreqv2_all.txt`, `proc_gpufreqv2_ls.txt`, `sys_mali0_attrs.txt`, `sys_mali0_subdirs.txt`, `dt_gpu_props.txt`, `dmesg_gpu.txt`.
- Дизассемблирование: `csffw_itcm.asm`, `kbase_program_cs.asm`, `kbase_prog_csg.asm`, `kbase_halt_save_csg.asm`, `kbase_wait_suspend.asm`, `kbase_sched_kthread_p1.asm`, `gpufreq_mt6991.asm`, `gpufreq_wrapper.asm`, `gpueb.asm`, `mali_c_diff.patch`.

---

## Приоритизированный чеклист правок для `hakios-multiclient` / `hakios`

| # | Компонент | Что исправить | Приоритет | Отчёт |
|---|---|---|---|---|
| 1 | `mali.c` (`hakios_mali_group_create`) | Терминировать слот при `state != 0U` (сейчас пропускает `state == 2` SUSPENDED). | **P0** | [01](./01-ep-req-12cores-rca.md#4) |
| 2 | `mali.c` (`hakios_mali_group_create`) | Убрать ложную сверку `ep_fw == ep_req` (либо вызывать `STATUS_UPDATE` только в `state==1` и проверять `(compute \| (frag<<8) \| ((compute&0xf)<<16))`). | **P0** | [01](./01-ep-req-12cores-rca.md#4) |
| 3 | `mali.c` (`v11_phase2_suspend`) | Не слать `STATUS_UPDATE` после перехода CSG в `SUSPEND (2)` (либо переключать от `~csg_ack & 0x20` до `SUSPEND`). | **P1** | [01](./01-ep-req-12cores-rca.md#32) |
| 4 | `mali.c` (DVFS `mali_opp_target` / verify) | Использовать реальную Segment-3 OPP-таблицу (`GPUTOP[30]=1430 MHz`, `GPUTOP[43]=832 MHz`, `STACK[30]=832 MHz`) и читать `cur_freq`/`cur_out_freq` из `0xfc810000 + 0x44/0x4c` вместо `CON1`. | **P1** | [04](./04-gpueb-dvfs-re.md#4) |
| 5 | `mali.c` (`CS_REQ` в `group_create`/`ring_cs`) | Вернуть `0x1500U` вместо `0x0500U` — в точном соответствии с `mali_kbase_mt6991_r49.ko` (`program_cs` @ `0x7b0d4`). | **P1** | [02](./02-multiclient-csg-r49-re.md#1) |
| 6 | `BoardMali.cpp` + `mali.c` v2 | Расширить клиентский пул > 4, развязать `Client` от `AS[1..15]` и `CSG[0..7]`, включить `CSG_IDLE` event-driven переключение. | **P2** | [03](./03-boardmali-v2-architecture.md#1) |
| 7 | `BoardMali.cpp` | Разбить `gMaliLock` на `client->fLock` + `gSchedLock`, привязать `MiniIOSurface` clean/pin к surface-generation и fence completion, обеспечить строгий порядок teardown (`TERMINATE` -> `AS_DISABLE` -> `pgd` -> `BO`). | **P2** | [03](./03-boardmali-v2-architecture.md#2) |
