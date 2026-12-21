# Аудит кэшей шейдеров и пайплайнов (`HNIR` + `RAST_CACHE` + `rw_pipeline_cache`)

**Дата анализа:** 2026-12-10  
**Область:** `hakios-metal` (`metal_driver.m`, `air_panfrost.c`, `air_to_nir.c`, `air_metal.h`), Mesa Panfrost (`pan_shader.c`), система сохранения состояния (`init/var_store.c`).

---

## 1. Краткое резюме и измеренный эффект кэширования

Добавление незакоммиченного дискового NIR-кэша **`HNIR`** (`air_panfrost.c:2945-3213`) и кэша парсинга AIR-модулей **`AIR_MOD_CACHE_CAP`** (`air_to_nir.c:167-300`) дало резкий эффект на загрузку `SpringBoard`/`backboardd`:

| Метрика (`render pipeline ... took > 50 ms`, `backboardd`) | До `HNIR` (`fetch31..fetch34`) | С `HNIR` (`fetch37_ramoops.log`) |
|---|---|---|
| Количество медленных компиляций (`>50 мс`) | **60–79** за загрузку | **10** за загрузку |
| Время одной медленной компиляции | `58–154 мс` (медиана `~96–101 мс`) | **`51–85 мс`** (медиана **`54.0 мс`**) |
| Суммарная блокировка на медленных пайплайнах | **6,068 – 7,956 мс** | **576 мс** |

Однако аудит выявил **критические проблемы** в текущей реализации:
1. **`/private/var/tmp` стирается при каждой перезагрузке** — `var_store.c:97` **явно исключает** каталог `"tmp"` из архива на флеш, а `/private/var` — это `ramfs` (`mfs`). Поэтому `HNIR` и `mesa_shader_cache` работают только **внутри одной загрузки** (например, при рестарте или повторном создании пайплайна в сессии), а при холодном старте первые `10+` пайплайнов всё равно тормозят на `51–85 мс`!
2. **Data race / UAF и гонка потоков**:
   - `metal_driver.m:2267-2274` **не берёт** `rw_pipe_enter` при вызове `mesa.render_create`, ошибочно полагая, что `air_panfrost.c` делает это внутри `rwa_render_create`, однако `pipe_enter`/`pipe_leave` вызываются **только** в `rwa_clear_pass_levels` (`2157`) и `rwa_render_draw` (`3753`)!
   - `registered_constants` (`air_panfrost.c:1331, 1408`) индексируется **по адресу в памяти (`bitcode` pointer)**; при освобождении `NSData` в `MTLFunction` возможен use-after-free или ложное совпадение адресов (ABA).
   - `nir_cache_store` (`air_panfrost.c:3200`) использует `.tmp.%d` только с `getpid()` — два потока одного процесса, компилирующие один и тот же пайплайн, перезапишут один временный файл.
3. **Кэшируется только NIR, но НЕ машинный код Mali Valhall** (при этом `pan_shader.c:630` вообще откладывает компиляцию FS на первый `draw_vbo`!).

---

## 2. Детальный аудит всех уровней кэширования

### Уровень 1: ObjC кэш пайплайнов в `metal_driver.m` (`rw_pipeline_cache`, `rw_pipeline_stage_key`)

**Где:** `metal_driver.m:2245-2263`, `9460-9618`.

#### Что попадает в ключ `pipeKey`:
- `rw_pipeline_stage_key(fragment, pipeKey)` и `rw_pipeline_stage_key(vertex, pipeKey)`:
  - имя entry point (`NSString`), длина и байты AIR (`[air bytes]`);
  - значения function constants (`rw_stage_fc_entry`): `index`, `type`, `size` (`<= 64`), сырые байты.
- `struct rwa_render_shape` целиком (`pixel_format`, `blend`, `vertex_attribute`, `vertex_layout`, `sample_count`, `rasterizer_discard`, etc.).
- `depthAttachmentPixelFormat` и `stencilAttachmentPixelFormat`.

#### Выявленные дефекты:
1. **Отсутствие блокировки контекста Gallium (`pipe_enter` / `pipe_leave`) в `rwa_render_create` (ПОДТВЕРЖДЕНО — баг многопоточности)**:
   - В `metal_driver.m:2267-2274`:
     ```objc
     if (mesa.set_pipe_lock != NULL) {
         /* the library takes the lock itself, around the part that uses the context */
         render = mesa.render_create(...);
     }
     ```
   - Проверка `air_panfrost.c` показала, что `pipe_enter` / `pipe_leave` вызываются **только** в `rwa_clear_pass_levels` (`2157, 2168`) и `rwa_render_draw` (`3753, 3893`), и **НЕ вызываются** в `rwa_render_create` (`3250-3665`), хотя `rwa_render_create` вызывает `pipe->create_vertex_elements_state`, `pipe->create_blend_state` (`3571`), `pipe->create_depth_stencil_alpha_state` (`3577`), `pipe->create_vs_state` (`3588`) и `pipe->create_fs_state` (`3591`)!
   - В то же время `rwa_render_draw` или `rwa_finish` может исполняться в другом потоке (`backboardd` / `SpringBoard` / приложения с фоновой компиляцией пайплайнов), вызывая гонку внутри `panfrost_context` и `pan_bo` пула!
2. **Несоответствие лимита размера function constant (`64` vs `32` байта)**:
   - `rw_pipeline_stage_key` (`metal_driver.m:9534, 9601`) допускает константу размером до `64` байт, но `struct rwa_constant` (`air_metal.h:90`) имеет буфер `uint8_t data[32]`! Константы размером `33..64` байта (например, `float4x4` матрица = `64` байта!) обрезаются или отклоняются при передаче в `rwa_constants_register`.
3. **Неучтённые поля в `pipeKey`**:
   - Если в будущем появятся `linkedFunctions` (`fragmentLinked`), `alphaToCoverageEnabled` / `alphaToOneEnabled` (`sample_count`/pipeline flags) или `maxVertexCallStackDepth` — они не входят в `pipeKey`. Пока `linkedFunctions` явно отклоняются раньше, `pipeKey` для CoreAnimation `fixed_*` корректен.
   - `rw_pipeline_cache` (`NSMutableDictionary`) **неограниченно растёт** (никогда не вытесняет старые записи, хотя для `backboardd` это ~100–300 пайплайнов и безопасно по памяти).
4. **Недостаток `rw_pipeline_stage_key` на `bytes` AIR**:
   - Ключ `pipeKey` включает **целиком сырой биткод AIR** (десятки килобайт на каждую вставку в `NSMutableData`) вместо 256-битного `BLAKE3` дайджеста! При сотнях обращений это лишние копирования и хеширование десятков КБ в `NSDictionary`.

---

### Уровень 2: Реестр констант по указателю (`registered_constants` в `air_panfrost.c`)

**Где:** `air_panfrost.c:1331-1430`.

- `rwa_constants_register` запоминает связь `registered[i].bitcode = bitcode` (указатель на байты AIR в памяти процесса!).
- В `hash_registered_constants` и `rwa_render_create` поиск ведётся по диапазону адресов `[reg->bitcode, reg->bitcode + reg->size)`.
- **Критическая уязвимость (UAF / ABA коллизия)**:
  - В `metal_driver.m:9485` (`rw_function_air`) может создаваться временная копия `NSData` (`own`). Когда `MTLFunction` уничтожается (например, приложение создало библиотеку/функцию, скомпилировало пайплайн, освободило `MTLFunction`, а затем аллокатор выделил новый блок памяти по тому же виртуальному адресу для другого шейдера или `MTLFunction` с другими константами), `registered[i].bitcode` указывает на **освобождённую или переиспользованную память**, что приведёт либо к подстановке чужих function constants (артефакты рендеринга + неверный ключ `HNIR`), либо к некорректному кэш-хиту!
  - Массив `registered_constants` не защищён мьютексом при регистрации/чтении из разных потоков и при переполнении/очистке не отслеживает время жизни `NSData`.
- **Решение:** Вместо глобальной таблицы по указателю передавать `struct rwa_constant *` и `count` **явно аргументами** в `rwa_render_create` / `rwa_compute_create` (и хешировать их содержимое напрямую).

---

### Уровень 3: Дисковый кэш NIR (`HNIR` в `air_panfrost.c`) и `AIR_MOD_CACHE_CAP` (`air_to_nir.c`)

**Где:** `air_panfrost.c:2945-3213`, `air_to_nir.c:167-300`.

#### Разбор `HNIR` (`NIR_PIPE_CACHE_MAGIC = 0x52494E48`, `NIR_PIPE_CACHE_VER = 1`):
1. **Ключ кэша (`SHA1` / `BLAKE3` — `mesa_blake3`)**:
   - `"HAIRNIR1"` + версия `1` + `vertex_entry` + `vertex_bitcode` + `registered_constants(vertex)` + `shape_info` (`si` — маска vertex attributes, color attachments, sample count) + `fragment_entry` + `fragment_bitcode` + `registered_constants(fragment)`.
   - **Пропущенные компоненты ключа (риск битых шейдеров после обновления `libhakios-air`):**
     - Нет хеша версии компилятора / `BUILD_ID` / `nir_shader_compiler_options` (например, включение `nir_lower_wpos_center` при фиксе бага `gl_FragCoord` из Отчёта 01 сделает старые записи `HNIR` на диске **несовместимыми/ошибочными**, если `NIR_PIPE_CACHE_VER` не увеличить вручную!).
     - Не проверяются флаги `shape` (например, если в будущем `air_panfrost` начнёт делать NIR-lowering под `blend` или `pixel_format` на уровне NIR).
2. **Хранилище и эфемерность (`/private/var/tmp`)**:
   - По умолчанию `nir_cache_path` и `MESA_SHADER_CACHE_DIR` пишут в `/private/var/tmp/hakios-metal-cache/panfrost` (подтверждено в `fetch37_ramoops.log`: `libhakios-air (panfrost): shader cache /private/var/tmp/hakios-metal-cache/panfrost`).
   - В `hakios/init/var_store.c:97` в массиве `SKIP[]` первым элементом стоит `"tmp"`!
   - Поскольку `/private/var` — это `ramfs` (`mfs`), содержимое `/private/var/tmp` **никогда не переживает перезагрузку**, даже когда `var_store=1` активен!
3. **Потокобезопасность `HNIR`**:
   - В `nir_cache_store` (`air_panfrost.c:3200`): `snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid())` — гонка при записи из двух потоков одного процесса (оба пишут в один `.tmp.<pid>`, первый делает `rename`, второй получает ошибку или повреждает файл). Нужно добавлять `tid` / атомарный счётчик!
   - `static unsigned cache_hits, cache_misses` инкрементируются без `atomic` / мьютекса.
   - `nir_cache_load` не проверяет контрольную сумму всего файла (кроме `r.overrun` внутри `blob_reader` — при частичном повреждении файла возможно чтение битых байтов до конца буфера).

#### Разбор `AIR_MOD_CACHE_CAP` (`air_to_nir.c:167-300`):
- Кэширует распарсенный LLVM bitcode модуль (`32` слота, ключ: `blake3` + `size` байтов AIR).
- Имеет флаг `in_use` и мьютекс — **потокобезопасен** и предотвращает повторный парсинг одного и того же `.metallib` при компиляции разных функций из одной библиотеки (`fixed_frag_*`).
- **Риск:** при >32 активных `.metallib` (например, много приложений одновременно или крупные UI-фреймворки) начинается вытеснение по кругу/LRU, хотя `32` для `backboardd` в рамках 1 процесса обычно достаточно.

---

### Уровень 4: Кэш состояний растеризатора (`RAST_CACHE_MAX = 32` в `air_panfrost.c`)

**Где:** `air_panfrost.c:60, 486-508, 3440-3470`.

- В `struct rwa_device` хранится фиксированный массив `rast_cache[32]` (`RAST_CACHE_MAX = 32`).
- Поиск — линейный перебор (`O(32)`).
- **Проблема при переполнении (`32` слота):** при заполнении 32 записей вытесняется слот `0` (FIFO/фиксированный слот 0), и при удалении `pipe->delete_rasterizer_state` в Panfrost / смене состояния делается лишняя работа; при 33+ уникальных комбинациях (`cull_face`, `front_ccw`, `depth_clip`, `scissor`, `fill_mode`, `offset`) возникает thrashing слота 0. Увеличение до `128` + LRU/ring-вытеснение стоит копейки памяти (~8 КБ).

---

### Уровень 5: Почему остаются `51–85 мс` компиляции и отложенный `draw_vbo` в Mesa (`pan_shader.c`)

#### Наблюдение из кода (`air_panfrost.c:3588-3595` + `pan_shader.c:630`):
1. В `rwa_render_create` вызываются:
   - `pipe->create_vs_state(...)` → для VS обычно компилирует сразу.
   - `pipe->create_fs_state(...)` (`air_panfrost.c:3591`) → **НЕ компилирует Valhall машинный код FS**, если `!nir->info.separate_shader`!
   - Проверка `mesa-main/src/gallium/drivers/panfrost/pan_shader.c:630` показывает, что `panfrost_create_shader_state` при `!nir->info.separate_shader` откладывает вызов `panfrost_new_shader_state` (компиляцию NIR → Valhall ISA) **до первого `draw_vbo`** (`panfrost_update_shader_variant`), чтобы знать точный blend/format/MSAA ключ!
   - Именно поэтому в логах даже без `HNIR` поле `times_ms[4]` (`create_fs_state`) часто показывало `0–2 мс`, а реальная компиляция Valhall-бэкенда происходила **внутри первого кадра `rwa_render_draw`**, вызывая скачок времени кадра (`frame hitch`)!
2. А при холодном старте (пустой `/private/var/tmp`), когда `HNIR` промахивается:
   - Парсинг LLVM bitcode + `air_to_nir` + оптимизации NIR для `fixed_frag_lph_cph` занимают **`51–85 мс`** на CPU прямо на критическом пути `backboardd` (и без `HNIR` было `78–154 мс`).
   - При попадании в `HNIR` десериализация готового `nir_shader` из `blob` занимает `< 1–2 мс`!

#### Достаточен ли один `HNIR`?
**Нет!** По двум причинам:
1. **При первом холодном запуске без персистентного диска** `HNIR` пуст (`10` пайплайнов × `~55 мс` = `576 мс` статтеров в `fetch37`, плюс фрагментный бэкенд Valhall в первом `draw_vbo`).
2. **Даже при попадании в `HNIR`** (`nir_deserialize` за ~1 мс) остаётся время **компиляции NIR → Valhall ISA в Mesa (`panfrost`)** при первом `draw_vbo`! Чтобы убрать и `51–85 мс` AIR→NIR на холодном старте (между загрузками), и Valhall-компиляцию в `draw_vbo`:
   - Нужно перенести кэш **из `/private/var/tmp` в персистентный путь** под `/private/var/db/hakios-metal-cache` (или `/private/var/mobile/Library/Caches/hakios-metal-cache`, который `var_store` сохраняет на флеш!), и включить **Mesa `disk_cache`** (чтобы Panfrost кэшировал скомпилированный Valhall-бинарник в тот же персистентный каталог!).

---

## 3. План исправлений и усиления кэшей

| Приоритет | Действие | Файлы | Ожидаемый эффект |
|---|---|---|---|
| **P0** | Перенести каталог кэша по умолчанию из `/private/var/tmp/...` в `/private/var/mobile/Library/Caches/hakios-metal-cache` (или `/private/var/lib/hakios-metal-cache`, не входящий в `SKIP[]` в `var_store.c`) и пробросить туда `MESA_SHADER_CACHE_DIR` | `air_panfrost.c`, `var_store.c` (проверка квоты размера, например лимит 32–64 МБ, чтобы не раздувать архив `var_store`) | **0 холодных AIR→NIR и Valhall-компиляций между перезагрузками** (устранение оставшихся `576 мс` / `10` лагов на старте `backboardd`). |
| **P0** | Взять `pipe_enter()`/`pipe_leave()` (или `MESA(render_create, ...)`) вокруг Gallium-вызовов в `rwa_render_create`, `rwa_render_destroy`, `rwa_sampler_create`, `rwa_compute_create`, `rwa_finish` | `air_panfrost.c`, `metal_driver.m:2267` | Устранение гонки контекста `panfrost_context` между потоками. |
| **P0** | Удалить pointer-keyed `registered_constants`: передавать `(constants, count)` явно в `rwa_render_create` и расширить `rwa_constant.data` до `64` байт (под `float4x4`) | `air_metal.h`, `air_panfrost.c`, `metal_driver.m` | Исключение UAF/ABA коллизий и обрезания 64-байтных function constants. |
| **P1** | Включить в ключ `HNIR` версию/билд-хеш компилятора (`NIR_PIPE_CACHE_VER` + хеш `nir_options` + дата/CRC таблицы снижений) и добавить `CRC32C`/`BLAKE3` всего блоба; в `nir_cache_store` писать во временный файл `%s.tmp.%d.%llu` (с `tid` / atomic counter) | `air_panfrost.c:2945-3213` | Безопасная многопоточная запись кэша и автоматическая инвалидация при обновлении `libhakios-air`. |
| **P1** | В `metal_driver.m` заменить хранение полного AIR-биткода в `rw_pipeline_cache` `pipeKey` на 32-байтный `BLAKE3`/SHA256 дайджест функции + привязанный флаг `swizzle` / `render_shape`; увеличить `RAST_CACHE_MAX` с `32` до `128` | `metal_driver.m`, `air_panfrost.c:60` | Снижение расхода памяти и CPU в `NSDictionary` при поиске пайплайнов. |
| **P2** | Проверить прогрев `Mesa disk_cache` (Valhall ISA) и при возможности pre-compile основных `fixed_frag_*` вариантов, либо перенести компиляцию в асинхронный пре-вормер `backboardd` | `pan_shader.c` / env `MESA_SHADER_CACHE_DISABLE=false` | Устранение микро-фризов первого `draw_vbo` на новых UI-эффектах. |
