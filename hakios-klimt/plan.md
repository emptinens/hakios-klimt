# План: полный GPU (Mali-G925) с ускорением Metal на HakiOS klimt

## Чеклист
- [x] Подъём CSF MCU (GPUFREQ cmd=7 перед SLEEP→EB_ON)
- [x] C1 discovery, C2 bind, C3 первое исполнение, C4 первый шейдер
- [x] C5/H1 повторные сабмиты на одном CS (resume через RESUME=3)
- [x] H2c сигнал завершения (SYNC_ADD32; SYNC_ADD64 отвергается)
- [x] Работа закоммичена: github.com/emptinens/hakios-klimt, ветка `klimt-gpu`
- [x] Чистка harness `mali.c` (регрессия C4/H2c/H1d зелёная)
- [x] H3 второй CS в группе, H4 suspend/resume посреди стрима (один бут, оба ok=1)
- [x] IRQ вместо поллинга (JOB 638 / MMU 637 / GPU 636; MMU бит 16 = завершение команды AS0)
- [x] C6: группа на пользовательской VM (AS1, таблицы и BO в wired-памяти) исполняет задание
- [x] HakiosMali v1 (IOKit): BO, VM bind, группа, submit (CALL), wait; userland-тест 6 заданий на одной очереди ok=1
- [ ] HakiosMali v2: точные структуры panthor, syncobj, несколько клиентов/VM
- [x] Mesa panfrost под iOS 16.5 через darwin-drm, compute-тест из userland
- [x] GLES через `eagl.c` (OpenGL ES 3.1, тест треугольника ok=1; eagl.c/IOSurface ещё нет)
- [x] GL рисует в IOSurface (EGLImage из IOSurface, запрос 0x7e HakiosMali): mali-gl-surface ok=1
- [x] CoreAnimation в backboardd рисует через OpenGL ES на Mali (libhakios-gl, gl=1)
- [ ] Metal через gen-1 плагин, CoreAnimation на GPU

## Context
Mali-G925 (CSF, arch 13, GPU_ID 0xd8300015) поднят до «ручной CS-стрим исполняет compute-шейдер» (C1–C5, H1, H2c закрыты). Цель — полноценный GPU с ускорением Metal в iOS 16.5 userland klimt (SpringBoard/backboardd уже грузятся, экран сейчас рисует CPU через `drivers/iokit/MiniIOMobileFramebuffer.cpp`). Текущий метод — одна гипотеза за бут в boot-path harness `drivers/board/mali.c`, инструкции кодируются вручную. Цикл бута остаётся ручным (решение пользователя), поэтому ускорение достигается сокращением числа бутов и повторным использованием готового, а не автоматизацией прошивки.

Решения пользователя: userland остаётся iOS 16.5; ядро — свой HakiosGPU-Mali; цикл бута — как есть; файл плана — `hakios-klimt/plan.md`.

## Что уже есть и переиспользуется (главный ускоритель)
- **Готовый Metal-стек HakiOS** (для Adreno, redwood): плагин Metal под iOS 16.5 и 26/27 (`components/metal/`), CoreAnimation через него рисует экран; на 16.5 было 100–118 fps.
  - Gen-1 (Gallium): `components/metal/src/metal_driver.m` → `libhakios-air.dylib` (API `rwa_*` поверх Mesa Gallium + AIR-фронтенд `components/metal/tools/mesa/air`). GPU-специфика — в основном в Mesa-драйвере под ним.
  - Gen-2 (прямые стримы): `components/metal/plugin/` (hakios-metal, pm4/a6xx, fake GPU, тесты).
- **Схема ядро↔Mesa**: `drivers/iokit/BoardGPU.cpp` (HakiosGPU) отвечает на запросы Linux DRM как IOKit user client; `components/metal/tools/mesa/darwin-drm/darwin_drm.c` подменяет libdrm (номер ioctl = селектор). Плюс запрос 0x7e — IOSurface как GPU-буфер.
- **GLES-заглушка** `userland/userland/src/eagl.c` поверх Mesa — тот же Gallium-стек.
- **Mesa ≥ 25.1** поддерживает G925 (panfrost Gallium + panvk); бэкенд `pan_kmod` для panthor.
- **Linux panthor** (GPL-2.0 OR MIT) поддерживает G925 (серия Gx20/Gx25, FW arch 13.8, VKCTS); патчи MT8196 (тот же G925 + GPUEB): мейлбокс GPUEB, pmdomain/DVFS, ASN hash — референс для ядра.
- **Ground truth без бутов**: пробники stock libmali на Android — `hakios-klimt/dumps/gpu/csprobe/` (csprobe GLES, vkprobe Vulkan).
- **Наш mali.c**: доказанные детали платформы (GPUFREQ cmd=7, EB_ON, загрузка FW `fw/mali_csffw.bin`, раскладка csg_reg/MCU_SHARED, RESUME=3, только SYNC_*32).

Итоговый стек: Metal.framework → плагин gen-1 → libhakios-air (rwa) → Mesa panfrost Gallium → darwin-drm → **HakiosGPU-Mali (panthor UAPI)** → G925. GLES (eagl.c) идёт тем же путём бесплатно. Gen-2 с CSF-бэкендом — позже, ради производительности.

## Как сократить число бутов
1. Писать ядро по чужой проверенной логике (panthor, MT8196), а не биссектить кодировки.
2. Кодировки брать из Mesa genxml/`cs_builder.h`; семантику сверять пробниками на Android до бута.
3. **Много экспериментов за один бут**: тест-раннер прогоняет пакет кейсов с ресетом GPU между ними и печатает `ok=` на каждый. Например, 3 бута SYNC_ADD64 уложились бы в один.
4. Хостовые тесты: AIR→NIR→Valhall компиляция и сборка стримов на хосте; при необходимости fake CSF GPU (по образцу `components/metal/plugin/src/fake_gpu.cpp`).
5. Параллельные треки на хосте (Mesa-сборка, плагин) идут, пока ядро не готово.

## Фазы
### Ф0. Гигиена (сразу)
- Работа по klimt сейчас не закоммичена (`mali.c`, `hakios-klimt/`, `tools/make_klimt_boot.py`, правки `drivers.c`/`Kconfig`/`board.h`/`0001-build.patch`). Предложить пользователю коммит в отдельную ветку.
- Записать `hakios-klimt/plan.md` (этот план).
- Скрипт сборки образа с жёсткими проверками (`$status`, смена sha ядра, состав payload) — вместо ручной цепочки; а также скрипт снятия и разбора лога (`adb` + извлечение строк `ok=`).
- Harness mali.c: вычистить инструментацию H1 (`#if 0`-блоки, чекпоинты H1g, дамп H1i), оставить регрессионный набор C1–C5/H2c с вердиктами.

### Ф1. HakiosGPU-Mali: ядро драйвера
- Реорганизовать `drivers/board/mali.c` в драйвер (рядом `drivers/board/mali_*.c`): питание/FW/MCU (как сейчас), MMU и AS на клиента, BO (wired память + IOSurface), группы/очереди с планировщиком CSG, IRQ (JOB/GPU/MMU), suspend/resume (RESUME=3), reset/recovery, таймауты. Референс на каждый узел — соответствующий файл panthor (`panthor_fw.c`, `panthor_sched.c`, `panthor_mmu.c`, `panthor_heap.c`, `panthor_gpu.c`), MT8196 — для GPUEB/DVFS.
- H3 (второй CS) и H4 (suspend посреди стрима) закрываются здесь как тесты планировщика.
- Внутренний самотест-раннер: пакет кейсов за бут, ресет между кейсами, вердикт на каждый.
- Гейт: самотест проходит C3/C4/H2c, H3, H4 и восстановление после намеренного зависания за один бут; IRQ вместо поллинга.

### Ф2. UAPI panthor через IOKit
- В `drivers/iokit/` сервис HakiosGPU-Mali (по образцу `BoardGPU.cpp`): запросы panthor — DEV_QUERY, VM_CREATE/DESTROY/BIND, BO_CREATE/MMAP_OFFSET, GROUP_CREATE/DESTROY/SUBMIT/GET_STATE, TILER_HEAP_CREATE/DESTROY; drm-core — GEM_CLOSE, SYNCOBJ_* (timeline), PRIME-эквивалент через IOSurface (0x7e).
- `darwin_drm.c` — расширить под panthor (по необходимости).
- Гейт: userland-тест (порт C4/H2c на UAPI, запуск из `rc.jobs`) проходит.

### Ф3. Mesa panfrost на HakiOS
- Перейти на Mesa ≥ 26.3.1 в `components/metal/tools/mk-mesa.sh` / `mesa26`: собрать panfrost Gallium + компилятор Valhall под iOS 16.5 arm64 с darwin-drm; перенести наши патчи AIR-фронтенда.
- Хост: компиляция и сборка стримов через drm-shim/хостовую сборку Mesa — до бута.
- Гейт: offscreen-рендер и compute через Gallium на телефоне, выход в файл/лог совпадает с эталоном.

### Ф4. Ускорение UI на iOS 16.5
- GLES: `eagl.c` на panfrost — CoreAnimation в GLES-режиме рисует на GPU.
- Metal: gen-1 плагин (`metal_driver.m` + libhakios-air) на panfrost, публикация `MetalPluginName` на `IOAcceleratorES`; CoreAnimation в Metal-режиме.
- Дисплей: IOSurface-буферы как scanout/копия в `MiniIOMobileFramebuffer`.
- Гейт: экран блокировки и домашний экран рисует GPU, `metal_compute_test` проходит, fps измерен (`metal_fps=1`).

### Ф5. Производительность и полнота
- Gen-2 hakios-metal с CSF-бэкендом (если gen-1 упрётся в fps): стримы через genxml/cs_builder, tiler heap, AFBC, fake CSF GPU для тестов.
- DVFS/питание через GPUEB, многопроцессность (`metal_procs`), кэш скомпилированных стадий, стресс и hang-recovery.

## Риски
- FW: стоковый `mali_csffw.bin` (r49) против ожиданий panthor (arch 13.8 из linux-firmware) — сверить интерфейс (GLB_VERSION 3.10).
- MTK-специфика (GPUEB, ASN hash, ACTIVE_SLEEP_CONTROL) — частично уже решена в mali.c, остальное — из патчей MT8196.
- Gen-1 плагин писался под freedreno: возможны Adreno-специфичные обходы в `metal_driver.m`/libhakios-air.

## Верификация
- Каждый гейт — по строкам `ok=` в полном логе (ramoops или stdout userland-теста), с sha образа и проверкой payload; незаключительные прогоны помечаются как незаключительные.
- Хостовые тесты (`make test` в `components/metal/plugin`, хостовая Mesa) — до каждого бута.

## Первые шаги после утверждения
1. Записать `hakios-klimt/plan.md`.
2. Предложить коммит работы по klimt в ветку.
3. Ф0: скрипты сборки и разбора лога, чистка harness.
4. Ф1: каркас драйвера + самотест-раннер (первый бут — регрессия C1–C5/H2c внутри раннера).
