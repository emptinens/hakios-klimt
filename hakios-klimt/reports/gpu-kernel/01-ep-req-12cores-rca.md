# 01. RCA: 12-Core `ep_req not taken (wrote 0x10c0c, fw 0x10101)` и `TIMEOUT phase2_status_update`

## Краткий вывод (Executive Summary)

1. **GPU НЕ ограничен 1 ядром.** В тех же прогонах `fetch37_ramoops.log` аппаратный регистр `SHADER_READY_LO` (`HakiosMali: stat ... shaders=0xee0077 cyc=1419MHz`) подтверждает активную работу всех **12 shader-ядер** (`0xee0077`, popcount = 12) и частоту `1419–1425 MHz`.
2. **Предупреждение `mali: api group ep_req not taken (wrote 0x10c0c, fw 0x10101)` — ложная тревога + рассинхрон кэша/статуса в `mali.c`**, вызванная тремя факторами в `mali_csffw.bin` и `mali.c`:
   - В `mali_csffw.bin` поле `csg_out + 0x14` (`STATUS_EP_REQ`) **НЕ обновляется** при `CSG_REQ = START/RESUME` (`0x8042c0` / `0x804e6a`). Оно записывается **только** функцией `0x800122`, которая вызывается исключительно по запросу `CSG_REQ_STATUS_UPDATE` (бит 5 = `0x20`, `0x803d40` -> `0x8000c4` -> `0x800122`, либо в одном watchdog-пути `0x810308`).
   - Более того, `STATUS_EP_REQ` (`csg_out + 0x14`) в `mali_csffw.bin` (`0x8001d8..0x800204`) **не является прямым зеркалом `CSG_EP_REQ` (`csg_in + 0x34`)**: прошивка собирает его из внутренних байтов `compute_max` (`[r0, #0xc8]`), `fragment_max` (`[r0, #0xe0]`), ставит в биты `[19:16]` значение `compute_max & 0xf` (а не `tiler=1`!) и **не включает** поле приоритета `[31:28]`. Поэтому даже после реального `STATUS_UPDATE` при `ep_req = 0xe0010c0c` (как в `mesa78_sched_ramoops.log`!) прошивка возвращает `fw = 0x000c0c0c`, что все равно не равно `ep_req`!
   - В `fetch37_ramoops.log` значение `0x10101` в `csg_out + 0x14` было **устаревшим остатком** от предыдущего теста/группы с `1/1/1`, потому что `v11_phase2_suspend` перевел slot 0 в `SUSPEND` (`state == 2`), а `hakios_mali_group_create` проверял только `state == 1U || state == 3U` (`mali.c:2077` / `hakios-multiclient:2454`) и **пропустил `TERMINATE`** для состояния `2`, а при `START` не запрашивал `STATUS_UPDATE`.
3. **`TIMEOUT phase2_status_update` (`last_ack=0x10000022` / `0x30000012`)** возникает из-за того, что `v11_phase2_suspend` (`mali.c:1209-1228`):
   - запрашивает `STATUS_UPDATE` (`bit 5 = 0x20`) **после** перевода CSG-слота в `SUSPEND` (`state = 2`);
   - переключает бит относительно `csg_in` (`csf_read(csg_in + 0x00) ^ 0x20`), а не `csg_out` (`~csg_ack & 0x20`, как делает `mali_kbase_mt6991_r49.ko` в `kbase_csf_csg_update_status` @ `.text:0x89a08..0x89a1c`);
   - вдобавок, в `mali_csffw.bin` (`0x803d40`..`0x803f1a`), если MCU/CSG уже вошел в sleep/suspend или `GLB_SLEEP`, `0x803d4c` (`[0x20303b4] == 1`) пропускает обновление `csg_out[0]` и выходит по ветке `0x803ef8 -> 0x803f0e`.

---

## 1. Доказательства по логам `fetch37_ramoops.log` и `mesa78_sched_ramoops.log`

Из `hakios-klimt/dumps/gpu/logs/fetch37_ramoops.log`:
- `line 342`: `mali: global_init ACK=0x1000e MCU_STATUS=1 TILER_READY=0x1 SHADER_READY=0`
- `line 451–500`:
  - `mali: v11b phase2 SUSPEND start`
  - `mali: v11 p2 t=10ms CSG_ACK 0x30000011 -> 0x30000012` (переход в `state=2`, `STATUS_UPDATE` bit 5 = `0`)
  - `mali: TIMEOUT phase2_status_update last_ack=0x30000012`
- `line 927–982`: `CSG_ACK 0x20000033 -> 0x20000032` (`bit 5 = 1`) -> снова `TIMEOUT phase2_status_update last_ack=0x20000032`
- `line 999–1092`: `c6 ok=1 started=1 CSG_ACK=0x20000021 ...` -> `v11b phase2 SUSPEND start` -> `CSG_ACK 0x10000021 -> 0x10000022` -> `TIMEOUT phase2_status_update last_ack=0x10000022`
- После этого при запуске API-группы (`hakios_mali_group_create`):
  `mali: api group ep_req not taken (wrote 0x10c0c, fw 0x10101)`
- Далее при выполнении реальных Metal-шейдеров (`HakiosMali: stat`, строки с `46.092..66.210s`):
  `shaders=0xee0077 cyc=1419MHz` -> **включены и работают все 12 ядер!**

Из `mesa78_sched_ramoops.log` (где `mali.c` передавал приоритет `0xf` / `0xe` в `[31:28]`):
- `line 1551–1555`: `mali: api group ep_req not taken (wrote 0xf0010c0c, fw 0x10101)` -> `slot 0 ep cur=0 req=0x10101 state=0x1`
- Для slot 1 при `wrote 0xe0010c0c` фиксировалось `fw 0xc0c0c` (т.е. `compute=12`, `fragment=12`, `[19:16]=12`, `[31:28]=0`!).

---

## 2. Дизассемблирование `mali_csffw.bin`: как реально работают `EP_REQ` и `STATUS_EP_REQ`

### 2.1. Парсинг `CSG_EP_REQ` при `START` / `RESUME` (`0x804e6a`, сегмент `PT_LOAD#0` / ITCM `0x800000`)

Функция `0x804e6a` вызывается из обработчика `CSG_REQ` при `START` (`0x804366`) и `RESUME` (`0x804484`):

```armasm
; 0x804e6a (csffw_itcm.asm, r4 = csg_internal_state, r1 = csg_in)
  804e6e: ldr     r1, [r0, #0x4]        ; r1 = csg_in VA (0x4003000 + slot*stride)
  804e76: ldr     r0, [r1, #0x34]       ; r0 = CSG_IN_EP_REQ (csg_in + 0x34)
  804e7e: tst.w   r0, #0x100000         ; bit 20 (EXCL_COMPUTE / suspend_on_idle?)
  804e86: strb.w  r0, [r4, #0xc8]       ; [csg+0xc8] = compute_max = EP_REQ[7:0]
  ...
  804e98: tst.w   r0, #0x200000         ; bit 21
  804e9c: strb.w  r3, [r4, #0xca]       ; bit 20 -> bit 0 of [csg+0xca]
  804ea8: lsr.w   r1, r0, #0x8
  804eac: strb.w  r1, [r4, #0xe0]       ; [csg+0xe0] = fragment_max = EP_REQ[15:8]
  804ebc: ...                           ; bit 21 -> bit 0 of [csg+0xe2]
  804ecc: lsrs    r3, r0, #0x1c         ; r3 = priority = EP_REQ[31:28]
  804ed6: strb    r3, [r0, #0x17]       ; [csg+0x23] = priority (0x0c + 0x17 = 0x23)
```

Ключевые наблюдения:
1. Прошивка **действительно принимает** `compute_max` (`0x0c` = 12), `fragment_max` (`0x0c` = 12), маски `allow_compute` (`csg_in + 0x20`) и `allow_fragment` (`csg_in + 0x28`, копируются в `[r11, #40]` и `[r11, #560]` прямо перед `bl 0x804e6a` на `0x804350..0x804360`) и `priority` (`[31:28]`).
2. Прошивка **вообще не читает `tiler` (`EP_REQ[19:16]`)** при `0x804e6a` (считает tiler по `allow_other`/`[csg_in+0x30]`).
3. На пути `START`/`RESUME` (`0x8042c0..0x804520`) **НЕТ** вызова `0x800122` (обновления `STATUS_EP_REQ` в `csg_out + 0x14`)!

### 2.2. Формирование `STATUS_EP_CURRENT` (`+0x10`) и `STATUS_EP_REQ` (`+0x14`) в `0x800122`

Во всей прошивке `mali_csffw.bin` обнаружено **только два** вызова `0x800122`:
- `0x800118` — конец `0x8000c4`, вызываемой из `0x803da8` (обработчик `CSG_REQ_STATUS_UPDATE` бит 5 = `0x20`);
- `0x810308` — внутренний цикл обновления всех 8 слотов.

Сама функция `0x800122..0x800212` (`csffw_itcm.asm`, строки 107–179):

```armasm
; Чтение фактически выделенных ядер из регистров контроллера (0x40031010 / +0x2000 / +0x3014)
; popcount масок -> запись в csg_out + 0x10 (STATUS_EP_CURRENT)
  8001d4: ldr     r1, [r0, #0x8]        ; r1 = csg_out VA
  8001d6: str     r2, [r1, #0x10]       ; csg_out + 0x10 = STATUS_EP_CURRENT

; Сборка STATUS_EP_REQ (csg_out + 0x14):
  8001d8: ldrb.w  r2, [r0, #0xc8]       ; compute_max [7:0]
  8001dc: ldrb.w  r6, [r0, #0xe0]       ; fragment_max [15:8]
  8001e0: ldrb.w  r3, [r0, #0xca]       ; bit 20 flag
  8001e4: ldrb.w  r5, [r0, #0xe2]       ; bit 21 flag
  8001e8: and     r4, r2, #0xf          ; ВНИМАНИЕ: r4 = compute_max & 0xf !
  8001ec: orr.w   r2, r2, r6, lsl #8    ; bits [15:8] = fragment_max
  8001f0: and     r3, r3, #0x1
  8001f4: orr.w   r2, r2, r4, lsl #16   ; bits [19:16] = compute_max & 0xf (НЕ tiler!)
  8001f8: orr.w   r2, r2, r3, lsl #20   ; bit 20
  8001fc: and     r3, r5, #0x1
  800200: orr.w   r2, r2, r3, lsl #21   ; bit 21
  800204: str     r2, [r1, #0x14]       ; csg_out + 0x14 = STATUS_EP_REQ
```

**Математическая проверка результата в `mesa78_sched_ramoops.log`:**
- `mali.c` записал `ep_req = 0xe0010c0c` (`compute = 12 = 0x0c`, `fragment = 12 = 0x0c`, `tiler = 1`, `prio = 0xe`).
- По инструкции `0x8001e8..0x800204`:
  `0x0c | (0x0c << 8) | ((0x0c & 0xf) << 16)` = **`0x000c0c0c`**!
- Приоритет `[31:28]` (`0xe`) **не записывается** в `STATUS_EP_REQ`.
- Поэтому **точное** совпадение `ep_fw == ep_req` (`mali.c:2593`) **невозможно ни при каких обстоятельствах**, когда `tiler != (compute & 0xf)` или `prio != 0`!

---

## 3. Сравнение с `mali_kbase_mt6991_r49.ko`: как работает вендорный драйвер

### 3.1. `STATUS_UPDATE` в `mali_kbase` (`kbase_csf_csg_update_status`)

Поиск всех ссылок на `kbase_csf_csg_update_status` (`.text:0x898c4`) в `mali_kbase_mt6991_r49.ko` показал **только два места вызова**:
- `0x02734`: `mtk_debug_csf_dump_groups_and_queues` (отладочный дамп)
- `0x12b9c`: debugfs/dump helper (`kbasep_csf_csg_dump_print` / MTK debug)

То есть **`mali_kbase` НИКОГДА не вызывает `STATUS_UPDATE` при `START` или при `SUSPEND`**, а использует его только для debug-дампов активных слотов!
При этом сам `kbase_csf_csg_update_status` (`.text:0x8990c..0x89a20`) делает:
1. Если `mcu_state == 3` (`sleeping`), не трогает CSG (`.text:0x8990c..0x89944`).
2. Для каждого активного (не-NULL) слота вызывает:
   ```armasm
   89a08: bl    kbase_csf_firmware_csg_output  ; читает CSG_ACK (csg_out + 0x00)
   89a0c: mvn   w2, w0                         ; w2 = ~CSG_ACK
   89a14: mov   w1, wzr                        ; offset 0x00 (CSG_REQ)
   89a18: mov   w3, #0x20                      ; mask = BIT(5) (STATUS_UPDATE)
   89a1c: bl    kbase_csf_firmware_csg_input_mask
   ```
   То есть выставляет бит 5 как `(~CSG_ACK) & 0x20` (а не `CSG_REQ ^ 0x20`)!

### 3.2. Почему в `fetch37_ramoops.log` упал `TIMEOUT phase2_status_update`

В `hakios/drivers/board/mali.c` и `hakios-multiclient/drivers/board/mali.c:1174-1228`:
1. `v11_phase2_suspend` сначала отправляет `CSG_REQ_STATE = 2` (`SUSPEND`), ждёт `CSG_ACK & 7 == 2`, а **затем** (`mali.c:1210`) делает:
   ```c
   uint32_t su2_req = csf_read_gpu_u32(pgd, csg_in_va + 0x00U, &ok) ^ 0x20U;
   csf_write_gpu_u32(pgd, csg_in_va + 0x00U, su2_req);
   glb_in[0x08U / 4U] = glb_out[0x08U / 4U] ^ 1U;
   ```
2. В прошивке `0x803d40` (обработчик `STATUS_UPDATE`):
   - На `0x803d4c` проверяет `[0x20303b4] == 1` (состояние sleep/suspended) -> если `1`, прыгает на `0x803d66 -> 0x803dbc` и в конце на `0x803ef8 -> 0x803f0e`, **не обновляя `CSG_ACK` бит 5** (`0x803f1a` пропускается)!
   - Кроме того, в `fetch37_ramoops.log`:
     - `line 463`: `CSG_ACK 0x30000011 -> 0x30000012` (бит 5 = 0). Если в `csg_in` бит 5 уже не был равен `CSG_ACK & 0x20` (или `su2_req` стал совпадать с `CSG_ACK` после переключения `^ 0x20` на `csg_in`), прошивка при `req[5] == ack[5]` вообще не детектирует edge в `CSG_REQ ^ CSG_ACK`!
     - `line 927`: `CSG_ACK 0x20000033 -> 0x20000032` (бит 5 = 1), `line 1005`: `CSG_ACK 0x10000021 -> 0x10000022` (бит 5 = 1) — та же причина: **после перехода CSG в `SUSPEND (state=2)` (и/или при неверном XOR `csg_in` вместо `~csg_ack`)** обработчик `STATUS_UPDATE` либо не триггерится, либо обходит ack-путь `0x803f1a`.

### 3.3. Баг с `state == 2` в `hakios_mali_group_create`

В `hakios/drivers/board/mali.c` и `hakios-multiclient/drivers/board/mali.c:2453-2467`:
```c
uint32_t state = csf_read_gpu_u32(pgd, csg_out_va + 0x00U, &ok) & 0x7U;
if (state == 1U || state == 3U) {
    uint32_t now = mali_slot0_terminate_once(c);
```
- После `v11_phase2_suspend` (или после `mali_sched_set_state(c, 2U)`) слот 0 остаётся в **`state == 2` (SUSPENDED)**.
- `hakios_mali_group_create` пропускает `TERMINATE`, оставляя старый контекст/suspend-буфер и старый `csg_out + 0x14 = 0x10101`!

---

## 4. Точные верифицированные исправления (Checklist)

1. **`hakios_mali_group_create` (`mali.c:2454`) — проверка `state != 0U`:**
   - Заменить `if (state == 1U || state == 3U)` на `if (state != 0U)` (терминировать и `SUSPENDED` слоты `state == 2U`).
2. **Убрать ложную проверку `ep_fw == ep_req` (`mali.c:2591-2595`):**
   - Ожидаемое значение `STATUS_EP_REQ` (`csg_out + 0x14`) в `mali_csffw.bin` (`0x8001d8..0x800204`) — это `(n_compute & 0xff) | ((n_fragment & 0xff) << 8) | ((n_compute & 0xf) << 16)` (без `tiler` и без `prio[31:28]`), и обновляется оно **только** при явном `CSG_REQ_STATUS_UPDATE` (`bit 5`).
   - Если нужно телеметрически читать `STATUS_EP_CURRENT` / `STATUS_EP_REQ`, необходимо:
     1) запускать `CSG_REQ_STATUS_UPDATE` (`(ack & ~0x20U) | ((ack ^ 0x20U) & 0x20U)`) **только когда слот в `START (state=1)`**;
     2) сравнивать `ep_fw & 0x000fffffU` с `(n_compute & 0xffU) | ((n_fragment & 0xffU) << 8) | ((n_compute & 0xfU) << 16)`.
3. **Исправить `v11_phase2_suspend` (`mali.c:1209-1228`):**
   - Либо отправлять `STATUS_UPDATE` **до** `SUSPEND` (пока CSG в состоянии `START`, и переключать бит от `csg_out`: `(csg_in & ~0x20U) | ((~csg_ack) & 0x20U)`), либо удалить post-suspend `STATUS_UPDATE` (как в `mali_kbase`, где `STATUS_UPDATE` после `SUSPEND` никогда не делается, а используется только `suspend_buf`).
4. **Не считать `ep_fw == 0x10101` ограничением на 1 ядро:**
   - Реальное количество активных ядер на G925 подтверждается через `SHADER_READY_LO` (`0x140`) == `0xee0077` и через GPU performance/shader counters, что уже видно в `fetch37_ramoops.log` (`shaders=0xee0077`).
