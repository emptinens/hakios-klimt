# 02. Multi-Client CSF: сравнение `mali_kbase_mt6991_r49.ko` / `mali_csffw.bin` с `hakios-multiclient`

## Краткий вывод (Executive Summary)

Анализ `mali_kbase_mt6991_r49.ko`, прошивки `mali_csffw.bin`, DT-свойств живого телефона (`mali@48000000`) и ветки `klimt-multiclient2` (`hakios-multiclient/drivers/board/mali.c`) показывает следующее:

1. **Что уже исправлено в `hakios-multiclient` (после `mainline-gpu-diff.md`)**:
   - В `global_init_on_boot` (`mali.c:930-941`) уже добавлены `CSF_GLB_REQ_IDLE_EN | CSF_GLB_REQ_COUNTER_EN`, `progress_timer = 0x00271000`, `idle_timer` (`MALI_IDLE_TIMER_VAL`), и убран `GLB_EVICTION_TIMER` (`MALI_GLB_EVICTION_TIMER = 0`).
   - В init GPU (`mali.c:4140-4147`) уже добавлены `MALI_COHERENCY_ENABLE = 0` (`ACE_LITE=0`, как `system-coherency = 0` в DT), `ASN_HASH = {0xb, 0xe, 0x0}` (как `l2-hash-values` в DT) и `L2_CONFIG |= BIT(24)`.
   - `AS_TRANSCFG` выставлен в `0x62000006ULL` (`mali.c:4310`), что **байт-в-байт** совпадает с `kbase_mmu_get_as_setup` (`0x527d8`: `transcfg = 6`) + `kbase_mmu_hw_configure` (`0x50d48`: `| 0x62000000`)!
2. **`CS_REQ` бит 12 (`0x1000`, `0x1501`)**:
   - В `mainline-gpu-diff.md` (по Panthor) предлагалось убрать бит 12 (`0x0501` вместо `0x1501`).
   - Однако дизассемблирование `mali_kbase_mt6991_r49.ko` (`program_cs`, `.text:0x7b0d4..0x7b0dc`) однозначно доказывает: **стоковый драйвер r49 для `mali_csffw.bin` ЯВНО ставит `0x1500`** (`mov w2, #0x1500; mov w3, #0x1500; bl kbase_csf_firmware_cs_input_mask`)! В `hakios-multiclient/mali.c:2537` его понизили до `0x0500U` под влиянием Panthor — для MT6991 r49 FW стоит использовать `0x1500U`.
3. **Почему на slot >= 1 было `EP_CURRENT = 0` и как это решает `mali_kbase` vs `mali.c` (`mali_sched_run`)**:
   - На G925 единственный аппаратный Tiler (`TILER_READY = 0x1`) и все 12 shader-ядер (`SHADER_PRESENT = 0xee0077`) при оверсубскрипции `12/12/1` на каждый CSG-слот арбитрируются прошивкой **строго в пользу активного/старшего по приоритету CSG**, пока тот не станет `CSG_IDLE` (если `IDLE_EN` включен и все очереди пусты/в `SYNC_WAIT`) или не будет переведён в `SUSPEND (state=2)`.
   - В `hakios-multiclient` добавлен host time-slicer `mali_sched_run` (`mali.c:2251-2392`, `TICK=10ms`, `SLICE=20ms`, `SUSPEND` -> `RESUME`), но в нём **нет** обработки событий `CSG_IDLE` от FW, **нет** `STATUS_UPDATE` на корректной фазе, **нет** `GLB_IDLE` / wake-on-IRQ, а главное — **число клиентов жестко привязано 1:1 к `MALI_CLIENTS = 4` слотам**, хотя само железо/FW (`mesa78_sched_ramoops.log:378`) имеет **`grp_num = 8` CSG-слотов** и **15 пользовательских `AS` (`AS1..AS15`)**, а `mali_kbase` поддерживает неограниченное число процессов через time-slicing, eviction и реюз AS-слотов.

---

## 1. Подробный diff: `mali_kbase_mt6991_r49.ko` vs `hakios-multiclient` vs `mainline-gpu-diff.md`

| Параметр / Регистр | `mali_kbase_mt6991_r49.ko` + DT (`mali@48000000`) | `hakios-multiclient` (`klimt-multiclient2`) | Рекомендация / Статус |
|---|---|---|---|
| `GLB_REQ_IDLE_EN` (`bit 10`) & `GLB_REQ_COUNTER_EN` (`bit 7`) | Включены: `kbase_csf_firmware_enable_gpu_idle_timer` (`src_mali_kbase_csf_firmware.c:3118`) ставит оба бита; управляется динамически `kbase_csf_firmware_glb_idle_timer_update` (`0x97e10`). | Включены в `global_init_on_boot` (`mali.c:930`: `req |= CSF_GLB_REQ_IDLE_EN \| CSF_GLB_REQ_COUNTER_EN`). Внимание: в `fetch37` и `mesa78` их ещё не было (`ACK=0x1000e`)! | **Проверить на железе с новым `mali.c`**; не сбрасывать эти биты. |
| `GLB_IDLE_TIMER` (`+0x80`) & `CONFIG` (`+0x84`) | DT `firmware-idle-hysteresis-time-us = 0`, `default-glb-pwroff-timeout-us = 0x0a` (10 мкс), `sleep-mode-enable = 1`. В `kbase`: `convert_dur_to_idle_count` (`src_mali_kbase_csf_firmware.c`). | `MALI_IDLE_TIMER_VAL` (`800 us`, arch timer source), `SLEEP_ON_IDLE = 0` (`mali.c:940-941`). | Совместимо; при желании сблизить с DT (`10 us` pwroff / hyst). |
| `GLB_PROGRESS_TIMER` (`+0x10`) | В `kbase`: ~5 сек (масштабировано >> 10). | `0x00271000U` (`mali.c:939`) — исправлено после `0x2710` в `fetch37`. | **ОК** (исправлено). |
| `CS_REQ` маска (`program_cs`) | `.text:0x7b0d4`: `mov w2, #0x1500; mov w3, #0x1500` -> ставит **биты 8, 10 И 12 (`0x1500`)** + `STATE=START(1)`. | `mali.c:2537`: `0x0500U \| 1U` (бит 12 убран из-за Panthor). | **Вернуть `0x1500U`** для `mali_csffw.bin` r49. |
| `AS_TRANSCFG` | `kbase_mmu_get_as_setup` (`.text:0x527d8`): `memattr = 0x00084c8d888d8f88`, `transcfg = 6`; `kbase_mmu_hw_configure` (`.text:0x50d48`): `\|= 0x62000000` (user AS) / `0x42000000` (AS0) -> **`0x62000006`** (`INA=0`, R/W WB, RA, SH_OS). | `mali.c:4310`: `0x62000006ULL`. | **ОК, полностью совпадает** (Panthor's `INA=7` -> `0x1c6` не используется в r49). |
| `ASN_HASH[0..2]` & `L2_CONFIG` | DT `l2-hash-values = <0xb 0xe 0x0>`. В `.text:0x448e4..0x44954` читает `asn_hash[0..2]` и включает бит 24 в `L2_CONFIG`. | `mali.c:4140-4147`: записывает `{0xb, 0xe, 0x0}` и `L2_CONFIG \|= (1U << 24)`. | **ОК, полностью совпадает.** |
| `COHERENCY_ENABLE` | DT `system-coherency = 0`. | `mali.c:4140`: `wr(mali_base + MALI_COHERENCY_ENABLE, 0U)`. | **ОК, совпадает.** |
| CSG-слоты и `AS` | `grp_num = 8` CSG-слотов, 16 AS (`AS0` = MCU, `AS1..AS15` = user). `kbase` мультиплексирует неограниченное число контекстов. | `MALI_CLIENTS = 4` (`BoardMali.cpp:73`), 1:1 к CSG `[0..3]` и `AS[1..4]`. 5-й клиент получает отказ. | **Требует рефакторинга (см. Отчёт 03).** |

### Доказательство по `program_cs` в `mali_kbase_mt6991_r49.ko` (`.text:0x7b0cc..0x7b11c`):
```armasm
   7b0cc: mov  w1, wzr                              ; offset = CS_REQ (0x00)
   7b0d4: mov  w2, #0x1500                          ; value = bits 8, 10, 12
   7b0d8: mov  w3, #0x1500                          ; mask  = 0x1500
   7b0dc: bl   93384 <kbase_csf_firmware_cs_input_mask>
   ...
   7b108: ldrb w2, [x21, #196]                      ; CS_STATE (1 = START)
   7b114: mov  w3, #0x7                             ; mask = CS_STATE_MASK
   7b118: bl   933d4 <kbase_csf_firmware_cs_input_mask>
```

### Доказательство по `kbase_mmu_get_as_setup` (`.text:0x527d8..0x527fc`):
```armasm
   527d8: mov  x8, #0x8f88
   527dc: mov  w9, #0x6                             ; transcfg base = 6 (ADRMODE_AARCH64_4K)
   527e0: movk x8, #0x888d, lsl #16
   527e4: movk x8, #0x4c8d, lsl #32
   527e8: movk x8, #0x8, lsl #48                    ; x8 = 0x00084c8d888d8f88 (MEMATTR)
   527ec: str  x8, [x1, #8]
   527f4: str  x9, [x1, #16]
```
Вместе с `0x62000000` в `kbase_mmu_hw_configure` это даёт ровно `0x62000006ULL`, как в `mali.c:4310`.

---

## 2. Как `mali_kbase_mt6991_r49.ko` управляет >4 контекстами, CSG-слотами и AS

### 2.1. Разделение сущностей: `kctx` != `AS` != `CSG slot`

В `mali_kbase_mt6991_r49.ko` три независимых уровня ресурсов:
1. **`struct kbase_context`** — создаётся на каждый `open("/dev/mali0")` без лимита в 4 клиента. Имеет собственные page tables (`pgd`), очередь групп команд (`queue_groups`), sync/BO.
2. **Аппаратные слоты `AS[1..15]`** (`kbase_ctx_sched_retain_ctx`, `.text:0x20d9c..0x20f40`):
   - У каждого `kctx` есть `as_nr` (изначально `-1`) и `retain_count` (`[x22, #11900]` / `#11904`).
   - При активации группы `kbase_ctx_sched_retain_ctx` проверяет, свободен ли прошлый `as_nr` контекста в битовой маске `as_free` (`[x20, #0x2d60]`).
   - Если прошлый `as_nr` занят другим контекстом (или `-1`), через `rbit` + `clz` выбирается свободный `AS` (`1..15`), с прежнего владельца (если его `retain_count == 0`) вызывается `kbase_mmu_disable` (`.text:0x20e88`) и ставится `kctx->as_nr = -1`, после чего `AS` перенастраивается на новый `pgd` (`mmu_update`, `.text:0x52588`).
3. **Слоты прошивки `CSG[0..7]`** (на MT6991 `grp_num = 8`, видно из `mesa78_sched_ramoops.log:378`):
   - `kbase_csf_scheduler_kthread` (`.text:0x76dd4..0x78ed4`) и `schedule_in_cycle` (`.text:0x75594`) работают по событиям (interrupts: `CSG_IDLE`, `PROGRESS_TIMER`, `DOORBELL`, `TILER_OOM`) и по периодическому **tick/tock** квантованию.
   - Когда готовых групп больше, чем слотов CSG (или когда резидентные группы конкурируют за единственный `Tiler`), планировщик:
     - Оценивает приоритеты и `idle`-статус слотов (на основе `CSG_ACK` бит `CSG_IDLE` + `STATUS_UPDATE` при необходимости);
     - Снимает неактивные/выработавшие квант группы через `halt_csg_slot` -> `save_csg_slot` (`CSG_REQ = SUSPEND (2)`, с таймаутом `CSG_SUSPEND_TIMEOUT_MS`), освобождая слот CSG и endpoints;
     - Программирует следующую готовую группу в свободный слот через `program_csg_slot` (`.text:0x7f504`), предварительно удерживая её `AS` через `kbase_ctx_sched_retain_ctx`.

### 2.2. Проблемы текущего `mali_sched_run` в `hakios-multiclient`

В `hakios-multiclient/drivers/board/mali.c:2251-2422`:
1. **`mali_sched_run` вызывается только из опросов (`poll`/`submit`)** при удержанном `gMaliLock`, с искусственным gate `MALI_SCHED_TICK_US = 10ms` и `SLICE = 20ms`. Если один клиент делает sync-wait, а другой подаёт кадр, переключение зависит от частоты поллинга и блокировок `gMaliLock`.
2. **Нет интеграции с прерываниями MCU (`CSG_IDLE`)**: `mali_sched_has_work(c)` проверяет только `sync[q*2] - seq < 0` в CPU-памяти, но не читает `CSG_ACK` (`CSG_IDLE` bit) и не сбрасывает ACK-флаги прерываний на CSG/GLB.
3. **Использование только слотов `0..3`**: `CSG[4..7]` и `AS[5..15]` не задействованы вообще, а 5-й процесс (`backboardd` + `SpringBoard` + `mediaserverd` + 2 приложения) получает `refused a client, all 4 slots in use`.
4. **Небезопасный `mali_sched_set_state(..., 2U)` (100 мс polling)**: во время `SUSPEND`/`RESUME` удерживается глобальный `gMaliLock`, блокируя ioctl всех остальных процессов на десятки/сотни миллисекунд.
