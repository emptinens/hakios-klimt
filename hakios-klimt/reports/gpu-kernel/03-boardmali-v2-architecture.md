# 03. Архитектура `BoardMali.cpp` + `mali.c` v2 для безопасного Multi-Process Metal

## Цель и текущие ограничения

В `hakios-multiclient` (`BoardMali.cpp` + `mali.c`, ветка `klimt-multiclient2`):
- **Жёсткая привязка `MALI_CLIENT_SLOTS = 4u` (`BoardMali.cpp:73`)**: клиент `fClient` напрямую привязан к `CSG[fClient]` и `AS[fClient + 1]`. 5-й процесс (`backboardd` + `SpringBoard` + `mediaserverd` + iOS-приложения) получает отказ (`"refused a client, all 4 slots in use"`, `BoardMali.cpp:344`).
- **Единый глобальный `gMaliLock` (`BoardMali.cpp:75`)**: держится на всех `externalMethod`, включая `vmBind` (маппинг 4К-страниц в цикле), `groupSubmit`, `hakios_mali_poll()` и `mali_sched_run()` (с `sleep_us(100)` до 100 мс внутри `mali_sched_set_state`!).
- **`clientClose` -> `releaseAll()` (`BoardMali.cpp:356-402`)**: уничтожает группу и VM синхронно с `terminate()` в `IOUserClient`, но без отдельного дренирования in-flight задач / привязок чужих `IOSurface` или защиты от аварийного `SIGKILL` во время активного GPU-кадра.
- **`surfaceBuffer` (`BoardMali.cpp:964-1028`)**: кэш-инвалидация/очистка (`cleaned`) привязана к `fBos[h]` одного клиента, а не к самому `MiniIOSurface` или моменту cross-process импорта/рендеринга.

---

## 1. Разделение уровней: `Client (N)` -> `VM/AS[1..15]` -> `CSG[0..7]`

По образцу `mali_kbase_mt6991_r49.ko` (см. Отчёт 02) в `mali.c` и `BoardMali.cpp` необходимо развязать клиентский хендл от аппаратных слотов:

### 1.1. Структура `mali_client` (до 32–64 одновременных клиентов)
- Вынести из фиксированного массива `mali_api.c[4]` динамический или расширенный пул `mali_client` (например, `MALI_MAX_CLIENTS = 32`), где:
  - `vm_id` / `pgd`: таблица страниц 4-level ARM64 (выделяется при `vm_create`, свободна от номера `AS`!).
  - `as_nr`: текущий назначенный аппаратный `AS` (`1..15`, либо `-1`, если вытеснен).
  - `group`: метаданные группы (`cs_count`, `queues[3]`: ring VA, user I/O pages, seqno, sync page, `suspend_buf`, `protm_buf`, `csg_slot = -1` или `0..7`, `state = INACTIVE / RESIDENT / SUSPENDED / HUNG`).
  - `heap`: `heap_ctx` и список chunk'ов (`tiler_heap`), привязанные к `pgd` клиента, а не к `CSG` слоту.

### 1.2. Аппаратный мультиплексор `AS[1..15]` (по алгоритму `kbase_ctx_sched_retain_ctx`, `.text:0x20d9c`)
- `AS0` всегда зарезервирован для MCU/прошивки.
- `AS1..AS15` (`15` аппаратных MMU Address Spaces, маска `uint16_t as_active_mask`) управляются LRU/refcount аллокатором:
  - При `program_csg_slot` (или при `vm_flush` для активного `AS`):
    1. Если `client->as_nr > 0` и `as_owner[client->as_nr] == client`: просто инкрементировать `as_ref[as_nr]`.
    2. Иначе найти свободный `AS` (с `as_ref == 0`, сначала неиспользованный, затем LRU).
    3. Если прежний владелец `old_client` существует: дождаться остановки его CSG (`SUSPEND`), выполнить `AS_COMMAND = UNLOCK / DISABLE` (`kbase_mmu_disable`), сбросить `old_client->as_nr = -1`.
    4. Запрограммировать `AS[as]` регистрами `TRANSTAB = client->pgd_pa | 0x2` (или mode), `MEMATTR = 0x00084c8d888d8f88ULL`, `TRANSCFG = 0x62000006ULL`, `AS_COMMAND = UPDATE (1)`, запомнить `client->as_nr = as`, записать `as` в `csg_in + 0x50` (`CONFIG`).
- При простом открытии **до 15 одновременных графических процессов** (`backboardd`, `SpringBoard`, `mediaserverd`, несколько iOS-приложений) вытеснения `AS` не происходит вообще — каждый процесс держит свой постоянный `AS`, без перезагрузки TLB.

### 1.3. Аппаратный планировщик `CSG[0..7]` (`grp_num = 8` в `mali_csffw.bin`)
- Использовать все **8 слотов CSG** (`csg[0..7]`), возвращаемых прошивкой в global block (`mesa78_sched_ramoops.log:378`: `grp_num=8`).
- Разделить два понятия:
  1. **Residency** (группа загружена в `CSG[0..7]`): до 8 активных групп живут в CSG одновременно без save/restore `suspend_buf`. Если активных групп > 8, неактивная группа выгружается через `SUSPEND (state=2)` -> `TERMINATE (state=0)` (сохраняя состояние в её `suspend_buf` / sync).
  2. **Endpoint Time-Slicing** (арбитраж единственного Tiler и 12 Shader-ядер между резидентными CSG):
     - **Event-driven переключение по прерыванию**: включить в `GLB_ACK_IRQ_MASK` и `CSG_ACK_IRQ_MASK` биты `CSG_IDLE` (`bit 8`) и `GLB_IDLE` (`bit 10`), а также использовать `JOB` / `EVENT` IRQ для немедленного пробуждения планировщика вместо `sleep_us(100)`.
     - При получении `CSG_IDLE` от активного слота или по истечении кванта (например, `20 ms` — только если другой CSG реально имеет непогашенные `seq`): переводить текущий слот в `SUSPEND (state=2)`, а ожидающий слот в `START/RESUME (state=1/3)` и **обязательно звонить kernel doorbell его очередям**.
     - Важно: `CSG_EP_REQ` для активного слота — `12/12/1`, `CS_REQ` — `0x1500 | 1` (см. Отчёт 02).

---

## 2. Разделение блокировок (`gMaliLock` -> мелкогранулярные локи)

Сейчас `gMaliLock` (`BoardMali.cpp:75`) блокирует **всё ядро Mali** на время:
- `waitFences` / `groupSubmit` (где внутри цикл до 2 с при `depth` throttling, `BoardMali.cpp:1175-1183`),
- `vmBind` (циклы маппинга тысяч 4K страниц),
- `mali_sched_run()` (`sleep_us(100)` в `mali_sched_set_state`).

**Рекомендуемая иерархия блокировок (строгий lock order):**
1. **`client->fLock` (`IOLock` на каждый `HakiosMaliUserClient`)**:
   - Защищает `fBos[]`, `fSyncobjs[]`, `fVm`, `fGroup`, `fHeap`, построение page tables (`pgd` у клиента свой!).
   - **`boCreate`, `vmBind` (запись PTE в `pgd`), `syncobjRequest` выполняются ТОЛЬКО под `client->fLock` — БЕЗ глобального локa!** Это убирает взаимные задержки между `backboardd` и приложениями при аллокации текстур.
2. **`gSchedLock` (`IOLock` в `mali.c`)**:
   - Берётся кратко только для: (a) MMU `AS_COMMAND` / `LOCK_FLUSH` при уже выбранном `as_nr`, (b) операций над `CSG[0..7]` и `GLB`, (c) выделения/освобождения `client_id`, `as_nr`, `csg_slot`, `user_db`.
   - **Никогда не держать `gSchedLock` во время ожидания прерываний (`msleep`/`irq_sleep`) или polling `SUSPEND`!** Вместо busy-wait под локом переводить слот в состояние `SUSPENDING`, снимать лок, ждать IRQ-уведомления с таймаутом (completion/event wait), затем снова брать `gSchedLock` и завершать переход.
3. **`gIrqSpinLock` (IOSimpleLock)**:
   - Только для ISR (`JOB` / `MMU` / `GPU` IRQ): чтение `JOB_IRQ_STATUS` / `CSG_OUT` / пробуждение `thread_wakeup` ожидающих тредов.

---

## 3. Cross-process `IOSurface` sharing & Cache Coherency

В `BoardMali.cpp:964-1028` уже заложена базовая поддержка `MiniIOSurface` через `IOSubMemoryDescriptor::withSubRange(s->memory, PAGE_SIZE, size, ...)`, однако для реальной связки `App -> backboardd / SpringBoard` нужно исправить 3 узких места:

1. **Единая кэш-политика и `clean/invalidate` при передаче между процессами**:
   - Приложение рендерит в `IOSurface` через GPU (GPU не когерентен с CPU, `system-coherency = 0` в DT), или CPU пишет в текстуру через WC/cached mmap, затем передаёт `IOSurfaceID` в `backboardd`.
   - Проблема в `BoardMali.cpp:1023-1024`: флаг `fBos[h].cleaned` хранится в локальной структуре клиента, поэтому второй процесс (`backboardd`) не знает, грязны ли кэши CPU для этой `IOSurface`, и `flushSurfaces()` очищает только локальный список BO.
   - **Решение**:
     - Все GPU-доступные `IOSurface` (`MiniIOSurface`) должны маппиться в GPU как **`MEMATTR` cached/uncached единообразно** (или при `CPU->GPU` перед `groupSubmit` с surface-BO выполнять `clean_dcache` на основе `surface->dirty_gen`, а при `GPU->CPU` чтении — `inval_dcache` только если маппинг у CPU не Write-Combine).
     - Оптимально для UMA ARM64 без IO-coherency: маппить пользовательские `IOSurface` на CPU как **Write-Combine (`kIOMapWriteCombineCache`)** (что уже делает `boCreate` в `BoardMali.cpp:930`, а в `MiniIOSurface` нужно проверить, не мапится ли он как `DefaultCache` в userspace!). Если `MiniIOSurface` мапится в приложение как `DefaultCache` (WB), то `flushSurfaces()` обязан вызываться **перед каждым `groupSubmit`**, если `surface->writeSeed != bo->cleanSeed` (инкрементировать seed при CPU unlock/lock в `MiniIOSurface`), а **не** хранить только per-BO seed.
2. **Удержание жизни `IOSurface` до завершения GPU-команд (In-flight fence pinning)**:
   - Сейчас `MiniIOSurfaceGPUDrop` вызывается сразу при `kDrmGemClose` (`BoardMali.cpp:1355-1364`), даже если командный буфер с этой поверхностью ещё в очереди на GPU!
   - **Решение**: каждый `groupSubmit` должен снимать `BO`/`surface` refcount (или привязывать `retain` списка активных surfaces к `seq` на очереди) и вызывать `GPUDrop` + освобождать `IOMemoryDescriptor` только после достижения `sync[q*2] >= submit_seq` (либо при `group_destroy` после `TERMINATE`!).
3. **Проверка `s->client != NULL` (`BoardMali.cpp:974`)**:
   - Не блокировать shared surface, если он открыт несколькими процессами; `MiniIOSurfaceCopy(r->surface)` уже возвращает ссылку на общий kernel-объект.

---

## 4. Чистый Teardown (`clientClose` / `SIGKILL`) без утечек AS / CSG / BO / Doorbells

В `BoardMali.cpp:387-402` (`clientClose`) + `mali.c`:
Когда iOS-приложение падает или убивается (`SIGKILL`), XNU вызывает `IOUserClient::clientClose()`. В текущем коде возможны 3 проблемы:
1. Если процесс умер, пока его `CSG` активно исполнял команды (или в цикле `TILER_OOM` / `waitFences`), `hakios_mali_group_destroy` обязан:
   - Перевести `CSG` в **`TERMINATE (state = 0)`** и **дождаться `CSG_ACK & 7 == 0`** (таймаут 100 мс; если не ответил — мягкий reset слота/GPU);
   - **Пробудить всех ожидающих `waitFences`** (пометить `fOwner = false` и разбудить через `thread_wakeup`, не удерживая lock);
   - Освободить `user doorbell` (`mali_db_free`), `csg_slot`, очистить `heap` chunks и снять **все PTE в `pgd`**.
2. **Порядок очистки MMU (`AS`) при `vm_destroy` (`BoardMali.cpp:366-369`)**:
   - **Строгий инвариант**: сначала `TERMINATE` всех `CSG` этого клиента (чтобы ни один shader/tiler/MMU-транзакция больше не шла от этого `AS`), затем `FLUSH_PT` / `AS_COMMAND = UNLOCK` + `DISABLE` на `AS[as_nr]` (если `client->as_nr > 0`), затем освобождение страниц `pgd` и только в самом конце `memory->complete(); memory->release()` для `fBos[]`!
   - Нарушение порядка (освобождение страниц `fBos` до `TERMINATE` CSG или до `AS_DISABLE`) на Mali G925 немедленно порождает `MMU_PAGE_FAULT` / `DATA_INVALID` в чужих процессах, если физические страницы успеют перевыделиться ядром!
3. **Защита от double-close / race `externalMethod` vs `clientClose`**:
   - Использовать атомарный/под-локом флаг `fClosing`, отказывать новым `externalMethod` сразу при начале `clientClose`, ждать завершения активных `externalMethod` тредов (`fInFlightCount == 0`) перед `releaseAll()`.
