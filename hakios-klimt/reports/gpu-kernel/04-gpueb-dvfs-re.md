# 04. GPUEB DVFS Reverse-Engineering: `pll=(338000,...)kHz cyc=1425MHz target=832MHz ok=0`

## Краткий вывод (Executive Summary)

1. **`DUAL_COMMIT(idx=30, 30)` в `mali.c` НА САМОМ ДЕЛЕ СРАБОТАЛ (`ret=0`), а `ok=0` — это ошибка эталонной формулы в `mali.c:479`!**
   - По живому `/proc/gpufreqv2/gpu_working_opp_table` (MT6991 Segment 3) у домена **`GPUTOP` (GPU)** индексы **`[07..30]` зажаты (clamped) на частоте `1430000 kHz` (`1430 MHz`)** при напряжении `79375` (`793.75 mV`), тогда как у домена **`GPUSTACK`** (`/proc/gpufreqv2/stack_working_opp_table`) индекс **`[30]` действительно равен `832000 kHz` (`832 MHz`)**!
   - Код `mali.c:479` считал `target = 1612 - 26 * opp` (`= 832 MHz` для `opp = 30`) — это формула только для `STACK`, а **сравнивал** он её с `cyc = 1425 MHz` (счётчик циклов GPU измеряет `GPUTOP` такт = `1430 MHz`!). Из-за этого расхождения `1425 MHz vs 832 MHz` драйвер печатал `ok=0`, хотя реальная частота `GPUTOP` успешно поднялась с `421 MHz` до `1425–1430 MHz`!
2. **Почему `pll=(338000,338000,338000)kHz` на `0x4b81000c / 40c / 80c` не изменился**:
   - На MT6991 включён аппаратный контур **`HBVCFreq: On, HBVCVolt: On, DVFSMode: HW_LOOP, PTP3: On`** (`/proc/gpufreqv2/gpufreq_status`), а в `mtk_gpufreq_mt6991.ko` регистры `MFG_PLL_CON1` (`0x4b81000c`, `40c`, `80c`) отражают статический/fallback PLL, тогда как активная частота при `HBVC` / `HW_LOOP` контролируется `GPUEB` + `MFG_HBVC` (`0x4b840000`) и в стоке измеряется через **Fmeter** (`__gpufreq_get_fmeter_fgpu`, `.text:0x6610`) или читается из **GPUEB shared memory** (`gpufreq_shared_status` по физическому адресу `0xfc810000` + offsets `+0x44/+0x48` и `+0x4c/+0x50`).

---

## 1. Живые OPP-таблицы MT6991 Segment 3 (`klimt`)

Из живого дампа `hakios-klimt/dumps/gpu/live/proc_gpufreqv2_all.txt`:

- Конфигурация (`/proc/gpufreqv2/gpufreq_status`):
  - `SegmentID: 3`, `DualBuck: True`, `GPUEBSupport: On`, `PTP3: On`, `DVFSMode: HW_LOOP`
  - `HBVCFreq: On`, `HBVCVolt: On`, `AgingMargin: On`, `AVSMargin: On`, `ThermalProtect: On`
  - `WorkingOPPNum: 52` (`00..51`), `SignedOPPNum: 52`
  - `InFreq: 572/0, OutFreq: 572/0` (в простое)

- Сравнение **`gpu_working_opp_table` (`GPUTOP`)** и **`stack_working_opp_table` (`GPUSTACK`)**:

| OPP idx | `GPUTOP` Freq (`kHz`) | `GPUTOP` Volt / Vsram (`uV/10`) | `GPUSTACK` Freq (`kHz`) | `GPUSTACK` Volt / Vsram |
|---|---|---|---|---|
| `[00]` | `1612000` | `97000 / 97000` | `1612000` | `97000 / 97000` |
| `[03]` | `1612000` | `95000 / 95000` | `1534000` | `93125 / 93125` |
| `[04..06]` | `1508000` | `86250 .. 84375` | `1508000 .. 1456000` | `90625 .. 88125` |
| **`[07..30]`** | **`1430000` (CLAMPED!)** | **`79375 / 79375`** | `1430000 .. 832000` (`-26 MHz/шаг`) | `86250 .. 60500 / 75000` |
| **`[30]`** | **`1430000`** | **`79375 / 79375`** | **`832000`** | **`60500 / 75000`** |
| `[31]` | `1378000` | `78125 / 78125` | `806000` | `60000 / 75000` |
| `[35]` | `1196000` | `72500 / 75000` | `702000` | `60000 / 75000` |
| **`[43]`** | **`832000`** | **`63125 / 75000`** | `494000` | `60000 / 75000` |
| `[48]` | `572000` | `58125 / 75000` | `364000` | `60000 / 75000` |
| `[51]` | `338000` | `56250 / 75000` | `338000` | `60000 / 75000` |

**Ключевой вывод по таблице:**
- В линейной формуле `mali.c:479` (`target = 1612 - 26 * opp`) таблица `STACK` линейна на участке `[00..48]` (`1612 - 26*30 = 832 MHz`), а таблица **`GPUTOP` имеет полку (ceiling/floor clamp) `1430 MHz` на индексах `07..30`**!
- Индекс для реальной частоты **`GPUTOP = 832 MHz`** — это **`opp_gpu = 43`** (не `30`), а для `GPUTOP = 1430 MHz` подходит любой `opp_gpu` в диапазоне `7..30` (при этом экономнее всего по вольтажу/стеку при `1430 MHz` передавать `opp_gpu = 30`, `opp_stack = 30` — что и дало `1425–1430 MHz` в `fetch37_ramoops.log`!).
- При буте без вызова `DUAL_COMMIT` домен `GPUTOP` стоял на `~421–572 MHz` (`cyc=421MHz` в `fetch37`), а после `CMD_DUAL_COMMIT(30, 30)` частота `GPUTOP` встала на **`1425–1430 MHz`**.

---

## 2. Протокол GPUEB IPI / Mailbox и структура `gpufreq_shared_status`

Дизассемблирование `mtk_gpufreq_wrapper.ko` и `mtk_gpueb.ko` + DT `gpueb@4b000000`:

### 2.1. Аппаратный канал IPI (`mtk_gpufreq_wrapper.ko` + `mtk_gpueb.ko`)
- Mailbox `mbox0`: база регистров `0x4b09fd80` (init/set/clr/send/recv: `0x4b170000..0x4b170078`), IRQ GIC `0x260` (SPI 608).
- Функция `gpufreq_ipi_to_gpueb` (`mtk_gpufreq_wrapper.ko`, `.text:0x10e8..0x1140`):
  - Формирует пакет размером 8 dword'ов (`32` байта / `w3 = 8` slots) на канал `IPI_ID_GPUFREQ` (`w0 = g_gpueb_mbox_id`, в DT `send-table` slot `1`, size `8` words):
    - `word[0]` (`+0x00`): `magic` (читается из `.bss+0x74`, заполняется из shared/init)
    - `word[1]` (`+0x04`): `cmd_id` (`0..18`)
    - `word[2]` (`+0x08`): arg0 (например `0` или target)
    - `word[3]` (`+0x0c`): arg1
    - `word[4]` (`+0x10`): `opp_gpu` (для `CMD_DUAL_COMMIT`, `stp w20, w19, [sp, #24]` в `gpufreq_dual_commit` `@ 0x1d14`)
    - `word[5]` (`+0x14`): `opp_stack`
    - `word[6..7]` (`+0x18..+0x1c`): 0
  - Вызывает `mtk_ipi_send_compl_to_gpueb(ipi_id, 1 /* wait */, msg, 8, 10000 /* timeout_us */)`.
  - Код возврата ответа от GPUEB читается из `ackdata` (`.bss+0x50`).

### 2.2. Полная таблица команд `IPI_ID_GPUFREQ` (`.rodata+0x1b8` в `mtk_gpufreq_wrapper.ko`)

| `cmd_id` | Имя команды | Аргументы / Назначение |
|---|---|---|
| `0` | `CMD_INIT_SHARED_MEM` | Инициализация буфера `gpufreq_shared_status` по PA `0xfc810000` |
| `1` | `CMD_GET_FREQ_BY_IDX` | Запрос частоты по OPP idx |
| `2` | `CMD_GET_POWER_BY_IDX` | Запрос мощности |
| `3` | `CMD_GET_OPPIDX_BY_FREQ` | Поиск OPP idx по частоте |
| `4` | `CMD_GET_LEAKAGE_POWER` | Ток утечки (`gpufreq_get_leakage_power`, `.text:0x1570`) |
| `5` | `CMD_SET_LIMIT` | Установка лимита (thermal/PPM/etc.) |
| `6` | `CMD_POWER_CONTROL` | Включение/выключение питания `MFGSYS` |
| `7` | `CMD_ACTIVE_SLEEP_CONTROL` | Перевод GPUEB/MFG в active / sleep |
| `8` | `CMD_COMMIT` | Одиночный commit OPP |
| **`9`** | **`CMD_DUAL_COMMIT`** | **`gpufreq_dual_commit(opp_gpu, opp_stack)`** (`0x1cb4`) |
| `10` | `CMD_PDCA_CONFIG` | Конфиг PDCA |
| `11` | `CMD_UPDATE_DEBUG_OPP_INFO` | Обновление отладочной информации OPP |
| `12` | `CMD_SWITCH_LIMIT` | Вкл/выкл ограничителя в `limit_table` |
| `13..16` | `CMD_FIX_*` | Фиксация OPP / custom freq+volt |
| `17` | `CMD_SET_MFGSYS_CONFIG` | Конфигурация подсистем MFGSYS |

### 2.3. Карта `gpufreq_shared_status` (PA `0xfc810000`, `MEM_ID_GPUFREQ`)

Из функций `gpufreq_get_cur_*` в `mtk_gpufreq_wrapper.ko` (`.text:0x830..0x2170`) и `__gpufreq_set_shared_status` (`0x51b4`):
Все поля `TARGET_GPU` (`w2=1`) и `TARGET_STACK` (`w2=2`) GPUEB постоянно обновляет в общей памяти `0xfc810000` (размер `gpueb_mem_addr = 0xfc810000`, `size = 0x180000` по DT `gpueb@4b000000`):

| Offset (bytes) | `TARGET_GPU` (`+0x00`) | `TARGET_STACK` (`+0x04`) | Функция чтения в `mtk_gpufreq_wrapper.ko` |
|---|---|---|---|
| `+0x04` / `+0x08` | `cur_oppidx_gpu` | `cur_oppidx_stack` | `gpufreq_get_cur_oppidx` (`0xdc4`) |
| `+0x30` | `cur_temperature` | — | `gpufreq_get_cur_temperature` (`0x177c`) |
| **`+0x44` / `+0x48`** | **`cur_fgpu` (kHz)** | **`cur_fstack` (kHz)** | `gpufreq_get_cur_freq` (`0x830`) |
| **`+0x4c` / `+0x50`** | **`cur_out_fgpu` (kHz)** | **`cur_out_fstack` (kHz)** | `gpufreq_get_cur_out_freq` (`0x8fc`) |
| `+0x5c` / `+0x60` | `cur_vgpu` (`uV/10`) | `cur_vstack` | `gpufreq_get_cur_volt` (`0x9c8`) |
| `+0x64` / `+0x68` | `cur_vsram_gpu` | `cur_vsram_stack` | `gpufreq_get_cur_vsram` (`0xa94`) |
| `+0x7c` / `+0x80` | `cur_power_gpu` | `cur_power_stack` | `gpufreq_get_cur_power` (`0xb60`) |
| `+0xb4` / `+0xb8` | `cur_limit_idx_gpu` | `cur_limit_idx_stack` | `gpufreq_get_cur_limit_idx` (`0x2018`) |
| `+0xbc` / `+0xc0` | `cur_limiter_gpu` | `cur_limiter_stack` | `gpufreq_get_cur_limiter` (`0x20cc`) |
| `+0x100` | `0x20241029` (magic/version marker) | — | `__gpufreq_set_shared_status` (`0x51d8..0x51e0`) |

---

## 3. Разбор `pll=(338000,338000,338000)kHz` vs `cyc=1425MHz`

В `mtk_gpufreq_mt6991.ko`:
1. **`__gpufreq_get_pll_fgpu` (`.text:0x65a4..0x660c`)** читает `MFG_PLL_CON1` (`0x4b810000 + 0x0c`), SC0 (`+0x40c`), SC1 (`+0x80c`) и декодирует по формуле:
   ```c
   uint32_t con1 = readl(pll_base + 0x0c);
   uint32_t pcw = con1 & 0x3fffff;
   uint32_t postdiv = (con1 >> 24) & 0x7;
   uint32_t khz = (((uint64_t)pcw * 26000000ULL) >> 14) >> postdiv;
   ```
   (округляется до 10 kHz).
2. **`__gpufreq_get_fmeter_fgpu` (`.text:0x6610..0x6750`)** использует **аппаратный Fmeter** в том же блоке `g_mfg_pll_base + 0x40 / 0x44` (`0x4b810040`, `0x4b810044`) с `bit 4` polling, измеряя реальный такт с выхода MUX/HBVC (`0x9002`, `26000 * (post/pre) * cnt`)!
3. При включённом **`HBVCFreq: On` / `DVFSMode: HW_LOOP`** (`gpufreq_status`), GPUEB и блок **`MFG_HBVC` (`0x4b840000`)** управляют реальным тактированием через аппаратный DVFS-контур / FHCTL, не перезаписывая static `MFG_PLL_CON1` (`0x4b81000c`) на постоянной основе — поэтому static `CON1` продолжает показывать `338000 kHz` (OPP51 / boot reset value), в то время как `Fmeter` и GPU `CYCLE_COUNT` показывают реальную частоту **`1425–1430 MHz`**!

---

## 4. Точные исправления для `hakios/.../mali.c`

1. **Заменить формулу `target = 1612 - 26 * opp` (`mali.c:479`) на реальную Segment-3 таблицу / проверку по `gpufreq_shared_status`**:
   - Завести таблицу `gputop_opp_mhz[52]` (или считывать `cur_out_fgpu` / `cur_fgpu` по PA `0xfc810000 + 0x44 / 0x4c` после `mali_inval_range`!) — сразу увидите `cur_fgpu = 1430000 kHz`, `cur_fstack = 832000 kHz`, `cur_vgpu = 79375`, `cur_vstack = 60500`!
   - Проверять `ok`: для `opp_gpu = 30` ожидать `1430 MHz` (±5% по `cyc`), либо если целевая частота нужна ровно `832 MHz` — передавать `opp_gpu = 43` (или `opp_gpu = 30, opp_stack = 30`, если желателен `1430 MHz` TOP + `832 MHz` STACK, так как `1430 MHz` — отличный производительный режим без троттлинга, дающий `cyc = 1425 MHz`).
2. **Не использовать static `MFG_PLL_CON1` (`0x4b81000c`) как индикатор успеха DVFS**:
   - Чтение `CON1` остаётся `338000 kHz` при активном `HBVCFreq` / `HW_LOOP`.
   - Истину о частоте показывают:
     1) `gpufreq_shared_status` (`0xfc810000`: `+0x04/+0x08` oppidx, `+0x44/+0x48` cur_freq, `+0x4c/+0x50` out_freq);
     2) Аппаратный Fmeter (`0x4b810040 / +0x44` для TOP, `+0x440 / +0x444` для SC0, `+0x840 / +0x844` для SC1 — алгоритм `__gpufreq_get_fmeter_fgpu` `.text:0x6610`);
     3) Замер GPU `CYCLE_COUNT` (`cyc=1425 MHz`).
3. **Учёт лимита `opp_gpu` vs `opp_stack` и `limiter` из `shared_status`**:
   - Читать `cur_oppidx_gpu` (`+0x04`) и `cur_limit_idx_gpu` (`+0xb4`) из `0xfc810000` — это позволит сразу диагностировать, не зарезана ли частота термолимитом или `PTPOD`/`PTP3`.
