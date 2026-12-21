# Индекс отчётов: Metal UI-артефакты, аудит кэшей и план выхода на 120 FPS (`klimt` / iOS 16.5)

**Платформа:** Xiaomi 15T Pro (`klimt`, MT6991 / Mali-G925-Immortalis MC12, Panfrost Valhall arch 12)  
**ОС:** HakiOS (XNU + iOS 16.5)  
**Дата:** 2026-12-10

---

## Состав отчёта

1. **[01-black-edges-shadows-blur-rca.md](./01-black-edges-shadows-blur-rca.md)** — Глубокий RCA чёрных границ, теней, скруглений и размытия в UI iOS 16.5 под Metal, перечень проверенных «чистых» узлов, готовые патчи (C/ObjC) и спецификации автотестов (`metal_render_api_test.m`, `metal_ca_like_test.m`).
2. **[02-shader-pipeline-cache-audit.md](./02-shader-pipeline-cache-audit.md)** — Аудит кэшей (`HNIR`, `AIR_MOD_CACHE_CAP`, `RAST_CACHE_MAX`, `rw_pipeline_cache`, `rw_pipeline_stage_key`, `registered_constants`), гонок потоков, персистентности через `var_store` и отложенной компиляции Valhall FS в Mesa.
3. **[03-120fps-perf-roadmap.md](./03-120fps-perf-roadmap.md)** — Количественный разбор логов `fetch31`..`fetch37_ramoops.log`, бюджет кадра 120 Hz (`8.33 мс`), анализ `MiniIOMobileFramebuffer` + `klimt_panel.c` + TE GPIO 89 и дорожная карта (Gen-1 → Gen-2).

---

## Главные выводы (Executive Summary)

### 1. Чёрные края, тени и размытие в UI — два главных подтверждённых бага (P0) + три сопутствующих
- **Баг №1 (P0): Полная потеря `MTLTextureSwizzleChannels`** (`metal_driver.m:2517, 3165, 4233, 4255`; `air_panfrost.c:1599, 2718`). CoreAnimation рисует тени/маски/скругления как `R8Unorm` или `RG8Unorm` (`'LA08'`) со swizzle вида `(0,0,0,R)` или `(R,R,R,G)`. Из-за сброса swizzle Mali читает формат по таблице `pan_format.c` (`R001` / `RG01`), подставляя **`alpha = 1.0`** в прозрачные области (`0,0,0,1`), что при premultiplied blending даёт сплошной чёрный цвет вокруг кнопок, виджетов и рамок.
- **Баг №2 (P0): Игнорирование `MTLSamplerDescriptor.borderColor` + аппаратный квирк Mali-G925 (`PIPE_QUIRK_TEXTURE_BORDER_COLOR_SWIZZLE_FREEDRENO`)** (`metal_driver.m:2551`, `air_panfrost.c:704, 728, 1801, 1834`, `pan_screen.c:792`). `ClampToZero` мапится в `PIPE_TEX_WRAP_CLAMP_TO_BORDER` с `{0,0,0,0}`, но на Mali arch 12 железо прогоняет `border_color` через swizzle формата/вьюхи: на `R8`/`RG8` (`R001`/`RG01`) нулевой бордюр превращается в `(0,0,0,1)` — чёрный ореол при любом blur/clamp-to-zero! Дополнительно `inline_sampler_cso` отказывает на `border_color != 0` и зашивает `max_lod = 1000.0f` вместо `lod_min`/`lod_max`.
- **Баги P1/P2:** `gl_FragCoord` / `[[position]]` без `+0.5` (`nir_air.h:659` пропускает `nir_lower_wpos_center`); `rwa_texture_view` игнорирует `levels`/`slices` и не переносит `_copiedFrom` (`metal_driver.m:4219`); `setBlendColorRed:` — no-op (`metal_driver.m:6845`).

### 2. Кэш шейдеров и пайплайнов (`HNIR` + `rw_pipeline_cache`)
- `HNIR` уже сократил медленные компиляции (`>50 мс`) в `backboardd` с **60–79 (`6.1–8.0 с`)** до **10 (`0.58 с`)**.
- **Главный пробел:** кэш пишется в `/private/var/tmp/...`, а `var_store.c:97` **исключает `"tmp"`**, поэтому при каждой перезагрузке кэш пуст. Перенос в сохраняемый каталог `var_store` + включение Mesa `disk_cache` уберёт и холодные AIR→NIR (`51–85 мс`), и отложенную компиляцию FS в `draw_vbo` (`pan_shader.c:630`).
- **Критическая ошибка потокобезопасности:** `metal_driver.m:2267` не берёт `rw_pipe_enter` при вызове `mesa.render_create`, но в `air_panfrost.c` `pipe_enter`/`pipe_leave` вызываются только в `clear_pass_levels` и `render_draw` — при многопоточном доступе возможна гонка `panfrost_context`. Кроме того, `registered_constants` по адресу `bitcode` подвержен UAF/ABA, а `nir_cache_store` `.tmp.%d` конфликтует между потоками одного PID.

### 3. Путь к стабильным 120 FPS (с текущих 77.8 Hz / 34.1% `<= 8.5 мс` в `fetch37`)
- Сам Mali-G925 уже быстр (`tl: a` med `134 мкс`, p95 `2.02 мс`).
- Главный тормоз — **синхронный `MiniIOMobileFramebuffer::show()` (`8.21 мс` med, `12.01 мс` p95)**: `compose` (`1.88 мс`) + `copy` (`2.10 мс`) + ожидание панели (`1.22 мс`) + ожидание несинхронизированного TE (`3.27 мс`, т.к. софт-VSync `120.00 Hz` дрейфует относительно TE `120.25 Hz`). Пока `show()` спит на TE, `fSwapQueue` блокируется (`49` ожиданий за 5 сек).
- **Gen-1 без смены архитектуры выводит кадр в `~3.5–4.5 мс` (< `8.33 мс`)** за счёт: синхронизации `armVSync` по TE GPIO 89, выноса `te_wait`/`DSI0_START` из `show()` в фоновый double-buffered flip, 1-проходного NEON-копирования/Write-Combining памяти и async `MTLCommandBuffer` `commit`.

---

## Единый чеклист внедрения (по приоритету)

- [ ] **1. [P0 / UI]** Передать `MTLTextureSwizzleChannels` сквозь `metal_driver.m` → `air_metal.h` → `air_panfrost.c` (`pipe_sampler_view`) с композицией через `desc->swizzle`; добавить `'LA08'` в `drawable.m`. *(Отчёт 01, Патч A)*
- [ ] **2. [P0 / UI]** Передать `MTLSamplerDescriptor.borderColor` в `rwa_sampler_state`; в `bind_render_stage` пересчитывать `border_color` с учётом `PIPE_QUIRK_TEXTURE_BORDER_COLOR_SWIZZLE_FREEDRENO` и view swizzle; исправить `inline_sampler_cso` (`border_color != 0` и `lod_min`/`lod_max`). *(Отчёт 01, Патч B)*
- [ ] **3. [P0 / Стабильность]** Закрыть `rwa_render_create` (и остальные Gallium-вызовы) через `pipe_enter`/`pipe_leave`; заменить pointer-keyed `registered_constants` на явную передачу массива констант (до 64 байт). *(Отчёт 02)*
- [ ] **4. [P0 / Персистентность и FPS]** Перенести `HNIR` и `MESA_SHADER_CACHE_DIR` из `/private/var/tmp` в сохраняемый `var_store` путь (с квотой ~64 МБ), исправить `.tmp.<pid>.<tid>` в `nir_cache_store` и привязать ключ `HNIR` к версии компилятора. *(Отчёт 02)*
- [ ] **5. [P1 / UI]** Добавить `nir_lower_wpos_center` перед `nir_lower_frag_coord_to_pixel_coord` в `nir_air.h:658` (и поднять `NIR_PIPE_CACHE_VER`). *(Отчёт 01, Патч C)*
- [ ] **6. [P1 / UI]** Исправить `levels`/`slices` и наследование `_copiedFrom` в `rwa_texture_view`, реализовать `setBlendColorRed:`. *(Отчёт 01, Патчи A, D)*
- [ ] **7. [P1 / 120 FPS]** В `MiniIOMobileFramebuffer.cpp` + `klimt_panel.c`: привязать `armVSync` к фазе TE GPIO 89 и вынести `te_wait` + `DSI0_START` из `show()` (асинхронный double-buffer flip). *(Отчёт 03, G1.1–G1.2)*
- [ ] **8. [P1 / 120 FPS]** Проверить Write-Combining для `0xC0200000` (`panel_db`) + 1-проходный `NEON` copy/scale при 1 слое, добавить юнит-тесты из Отчёта 01 в `metal_render_api_test.m` и `metal_ca_like_test.m`. *(Отчёт 03, G1.3; Отчёт 01, §5)*
- [ ] **9. [P2 / 120 FPS]** Реализовать неблокирующий `commit` в `metal_driver.m` с трекингом GPU-fence на `IOSurface` (без `rwa_finish` на каждый command buffer). *(Отчёт 03, G1.6)*
