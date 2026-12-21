# RCA: Чёрные края, тени, скругления и размытие UI в iOS 16.5 под Metal (`klimt` / Mali-G925)

**Дата анализа:** 2026-12-10  
**Платформа:** Xiaomi 15T Pro (`klimt`, MT6991 / Dimensity 9400+, Mali-G925-Immortalis MC12, Panfrost Valhall arch 12), HakiOS (XNU + iOS 16.5).  
**Симптом:** В интерфейсе iOS 16.5 (`SpringBoard`, виджеты, кнопки, границы приложений) тени, скруглённые углы, мягкие рамки и слои размытия (`CABackdropLayer` / маски / тени) рисуются с **чёрными каймами / чёрным ореолом / чёрными областями**.

---

## 1. Краткое резюме (Executive Summary)

Трассировка всего графического стека (`metal_driver.m` → `air_to_nir.c` / `air_intrinsics.c` / `nir_air.h` → `air_panfrost.c` → Mesa `panfrost` Valhall arch 12 → `MiniIOMobileFramebuffer.cpp`) выявила **два основных подтверждённых корневых бага**, которые напрямую превращают прозрачные края/тени/маски CoreAnimation в **сплошной чёрный цвет `(0,0,0,1)`**, а также **три сопутствующих подтверждённых дефекта**.

### Сводная таблица выводов

| Статус | Дефект / Узел | Эффект на UI iOS 16.5 | Локализация |
|---|---|---|---|
| **ПОДТВЕРЖДЕНО (P0)** | **Полное игнорирование `MTLTextureSwizzleChannels`** в дескрипторах текстур, `IOSurface`-текстурах и `newTextureViewWithPixelFormat:...swizzle:` + отсутствие `'LA08'` в `drawable.m` | Двухканальные (`RG8Unorm` / `'LA08'`) и одноканальные (`R8Unorm` / `'L008'` / `'A008'`) маски/тени/глифы без swizzle читаются в Mali как `RG01` / `R001` (`alpha = 1.0` вместо канала `G` или `R`). Прозрачные края с alpha=0 превращаются в чёрный (`rgb=0, a=1`). | `metal_driver.m:2517, 3165, 4233, 4255`<br>`air_panfrost.c:1599, 2718`<br>`pan_format.c:458, 461`<br>`drawable.m:426-428` |
| **ПОДТВЕРЖДЕНО (P0)** | **Игнорирование `MTLSamplerDescriptor.borderColor` + аппаратный квирк `PIPE_QUIRK_TEXTURE_BORDER_COLOR_SWIZZLE_FREEDRENO` на Mali arch 12** | Сэмплер с `MTLSamplerAddressModeClampToZero` мапится в `PIPE_TEX_WRAP_CLAMP_TO_BORDER` с `border_color={0,0,0,0}`. На Valhall `arch >= 10` (`pan_screen.c:792`) железо прогоняет border color через swizzle формата: для `R8`/`RG8`/`BGRA8X` с `...1` в alpha нулевой бордер превращается в `(0,0,0,1)` — **чёрный ореол вокруг границ blur/теней/скруглений**. Кроме того `borderColor` (`OpaqueBlack`/`OpaqueWhite`) вообще не читается, а `inline_sampler_cso` портит `lod_min`/`lod_max`. | `metal_driver.m:2551-2563`<br>`air_panfrost.c:704, 728, 1801, 1834`<br>`pan_screen.c:792-793` |
| **ПОДТВЕРЖДЕНО (P1)** | **`gl_FragCoord` / `[[position]]` без смещения `+0.5` центра пикселя** | `air_to_nir.c` задаёт `pixel_center_integer = false`, но `nir_air.h` вызывает `nir_lower_frag_coord_to_pixel_coord` **без** предварительного `nir_lower_wpos_center`. На Valhall `arch >= 6` `frag_coord` возвращает целочисленные `(x, y)` вместо `(x+0.5, y+0.5)` — сдвиг на `-0.5 px` в SDF/AA скруглениях, `CA` масках и размытии (особенно в нечётных/тонких границах). | `air_to_nir.c:3872-3873`<br>`nir_air.h:658-659`<br>`pan_screen.c:825-826`<br>`nir_lower_frag_coord_to_pixel_coord.c:16-20` |
| **ПОДТВЕРЖДЕНО (P1)** | **`rwa_texture_view` игнорирует `levels`/`slices` и не разделяет `_copiedFrom` с родителем** | Вьюхи мип-уровней (для blur/downscale цепочек) или срезов массивов текстур (`levels.location != 0` / `slices.location != 0`) сэмплируют `level 0 / slice 0`; вьюха CPU-скопированной `IOSurface` (`'LA08'`) не обновляет буфер при чтении/записи родителя. | `metal_driver.m:4219-4231`<br>`air_panfrost.c:1599-1623` |
| **ПОДТВЕРЖДЕНО (P2)** | **`setBlendColorRed:green:blue:alpha:` — no-op (пустышка)** | При использовании `MTLBlendFactorBlendColor` / `BlendAlpha` константа блендинга всегда равна `{0,0,0,0}`. | `metal_driver.m:6845-6855` |
| **ПОДОЗРЕНИЕ (Watchlist)** | **Поведение `alpha_to_one` / `BGRX` (`MTLPixelFormatBGRA8Unorm` vs opaque surfaces) и `sRGB` view reinterpretation** | Если CA использует `MTLPixelFormatBGRA8Unorm_sRGB` view поверх `BGRA8Unorm` (или наоборот), при смешивании alpha-масок возможен гамма-сдвиг (потемнение полупрозрачных границ). Требует проверки по реальным вызовам CA после починки swizzle. | `metal_driver.m:4205-4231`<br>`pan_format.c` |
| **ЧИСТО (Verified Clean)** | Fixed-function blend factors (`MTLBlendFactor*`), `colorWriteMask` bit-swap, `MTLPixelFormatA8Unorm` (`000A`), `MTLLoadActionClear` `(0,0,0,0)` / `_clearMask`, framebuffer fetch (`air.render_target`), `MiniIOMobileFramebuffer` BGRA/YUV альфа-композитинг | Ошибки в этих узлах проверены по исходникам и **исключены**. | См. раздел 3 |

---

## 2. Подробный разбор подтверждённых корневых причин

### Причина 1 (P0): Потеря `MTLTextureSwizzleChannels` во всех путях создания и просмотра текстур + `'LA08'`

#### Механизм в iOS CoreAnimation / UIKit
Для рисования теней, скруглений, масок и глифов CoreAnimation активно использует:
1. Одноканальные и двухканальные текстуры (`MTLPixelFormatR8Unorm = 10`, `MTLPixelFormatRG8Unorm = 30`, а также `IOSurface` формата `'LA08'` — Luminance+Alpha 8+8 бит) с пользовательским swizzle:
   - Для маски/тени: `.swizzle = (Zero, Zero, Zero, Red)` или `(One, One, One, Red)` (для `R8Unorm`), либо `(Red, Red, Red, Green)` (для `RG8Unorm` / `'LA08'`).
   - В CoreAnimation `CGImage`/`IOSurface` `'LA08'` кодирует Luminance в байт 0 (`R`) и Alpha в байт 1 (`G`). В логах реального устройства (`fetch34_ramoops.log` surface 57, `fetch37_ramoops.log` surface 68) фиксируется именно этот формат:
     ```
     a surface the GPU cannot take as it is, copied instead (surface 68 is 'LA08' and Metal format 30 is '2C08')
     ```

#### Что делает наш код (точные ссылки)
1. **Дескриптор текстуры (`MTLTextureDescriptor.swizzle`) не читается вообще**:
   - `metal_driver.m:2517-2527` (`-newTextureWithDescriptor:`): заполняет `struct rwa_texture_shape` (`pixel_format`, `type`, `width`, `height`, `depth`, `mip_levels`, `array_length`, `sample_count`, `usage`), но **не содержит** поля `swizzle`.
   - `metal_driver.m:3165-3175` (`-newTextureWithDescriptor:iosurface:plane:`): аналогично не передаёт `swizzle`.
2. **`newTextureViewWithPixelFormat:textureType:levels:slices:swizzle:` явно выбрасывает `swizzle`**:
   ```objc
   // metal_driver.m:4233-4242
   - (id)newTextureViewWithPixelFormat:(NSUInteger)format
                           textureType:(NSUInteger)type
                                levels:(NSRange)levels
                                slices:(NSRange)slices
                               swizzle:(MTLTextureSwizzleChannels)swizzle
   {
       (void)swizzle;
       return [self newTextureViewWithPixelFormat:format textureType:type levels:levels
                                           slices:slices];
   }
   ```
   А геттеры в `metal_driver.m:4255-4260` всегда возвращают стандартный `(R, G, B, A)` и `swizzleKey = 0`:
   ```objc
   - (MTLTextureSwizzleChannels)swizzle {
       return MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleGreen,
                                            MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha);
   }
   - (uint32_t)swizzleKey { return 0; }
   ```
3. **В `air_panfrost.c` нет передачи swizzle в `pipe_sampler_view`**:
   - `air_panfrost.c:2718-2726`: создаётся `u_sampler_view_default_template(&tmpl, t->res, t->fmt->pipe)` с дефолтным swizzle формата из таблицы `pan_format.c`, а при `rwa_texture_view` (`air_panfrost.c:1599-1623`) переопределяется лишь `fmt->pipe`.
4. **Что при этом подставляет Mesa Panfrost (`pan_format.c`)**:
   - `mesa-main/src/panfrost/lib/pan_format.c:458`:
     `FMT(R8_UNORM, R8_UNORM, R001, L, VTR_IB)` → семплер читает `(r, 0, 0, 1)`!
   - `mesa-main/src/panfrost/lib/pan_format.c:461`:
     `FMT(R8G8_UNORM, RG8_UNORM, RG01, L, VTR_IB)` → семплер читает `(r, g, 0, 1)`!
   - `mesa-main/src/panfrost/lib/pan_texture.c:1324`:
     `cfg.swizzle = pan_translate_swizzle_4(iview->swizzle);` — аппаратный swizzle на Mali Valhall применяется **к уже развёрнутым каналам `mali_format`** (для `R8_UNORM` канал `R` в памяти — это `PIPE_SWIZZLE_X`; для `RG8_UNORM` в памяти лежат `(R, G)` = `(X, Y)`).

#### Почему получаются именно чёрные края / тени
Когда UIKit/CoreAnimation создаёт маску или тень как `R8Unorm` со swizzle `(0,0,0,R)` или `(R,R,R,R)`, или `RG8Unorm` / `'LA08'` со swizzle `(R,R,R,G)`:
- В пикселях фона/пустых краях вокруг виджета или кнопки значения в памяти `(r=0, g=0)` или `r=0`.
- Ожидается результат `(0, 0, 0, 0)` (полностью прозрачный пиксель при premultiplied blending `ONE + ONE_MINUS_SRC_ALPHA`).
- Из-за сброса swizzle в `(R, G, B, A)` Panfrost использует `RG01` / `R001` и выдаёт **`(0, 0, 0, 1)`**!
- При premultiplied alpha-блендинге `dst' = src + dst * (1 - src.a)`: при `src = (0, 0, 0, 1)` фон затирается (`1 - 1 = 0`) и остаётся **абсолютно чёрный цвет `(0, 0, 0, 1)`**!
- Кроме того, в `userland/userland/src/drawable.m:426-428` описаны лишь:
  `{ 10, 'A008', 1, 0, "MTLPixelFormatR8Unorm" }` и `{ 30, '2C08', 2, 0, "MTLPixelFormatRG8Unorm" }`, но `'LA08'` (`0x4c413038`, 2 байта/пиксель) отсутствует в таблице прямого маппинга. Из-за этого срабатывает CPU-копирование `copyFromSurface` (`metal_driver.m:3904`), а если клиент привязывает такую текстуру как `RG8Unorm` с swizzle `(R, R, R, G)`, потеря swizzle дополнительно искажает цвет (зелёный канал в `G`, и `A=1.0`).

---

### Причина 2 (P0): `MTLSamplerDescriptor.borderColor` + `ClampToZero` + аппаратный квирк Valhall `arch >= 10` (`PIPE_QUIRK_TEXTURE_BORDER_COLOR_SWIZZLE_FREEDRENO`)

#### Что происходит на стороне Metal → AIR → Panfrost
1. В Metal адресный режим `MTLSamplerAddressModeClampToZero` означает возврат `(0, 0, 0, 0)` (или `(0, 0, 0, 1)` для форматов без альфы согласно спецификации Metal) за пределами `[0, 1]`. Для `MTLSamplerAddressModeClampToBorderColor` цвет задаётся `[descriptor borderColor]`:
   - `MTLSamplerBorderColorTransparentBlack = 0` → `{0, 0, 0, 0}`
   - `MTLSamplerBorderColorOpaqueBlack = 1` → `{0, 0, 0, 1}`
   - `MTLSamplerBorderColorOpaqueWhite = 2` → `{1, 1, 1, 1}`
   (`sdks/iPhoneOS16.5.sdk/.../MTLSampler.h`).
2. **В `metal_driver.m:2551-2563`** метод `newSamplerStateWithDescriptor:` **вообще не читает `[descriptor borderColor]`** и не передаёт его в `struct rwa_sampler_state`:
   ```objc
   struct rwa_sampler_state s = {
       .address = { ... },
       .min_filter = ...,
       .mag_filter = ...,
       .mip_filter = ...,
       .compare_function = ...,
       .max_anisotropy = ...,
       .normalized_coordinates = ...,
       .lod_min = [descriptor lodMinClamp],
       .lod_max = [descriptor lodMaxClamp],
   };
   ```
3. **В `air_panfrost.c:1801-1802, 1834-1848`** (`rwa_sampler_create`):
   - И `RWA_ADDRESS_CLAMP_TO_ZERO`, и `RWA_ADDRESS_CLAMP_TO_BORDER` мапятся в `PIPE_TEX_WRAP_CLAMP_TO_BORDER`.
   - Поле `st.border_color` остаётся заполненным нулями `{0, 0, 0, 0}` (это видно также по `st.border_color_is_integer = 0`).
4. **КРИТИЧЕСКИЙ АППАРАТНЫЙ КВИРК Mali-G925 (`arch = 12`) в Mesa (`pan_screen.c:792-793`)**:
   ```c
   // mesa-main/src/gallium/drivers/panfrost/pan_screen.c:792-793
   caps->texture_border_color_quirk =
      dev->arch == 7 || dev->arch >= 10 ? PIPE_QUIRK_TEXTURE_BORDER_COLOR_SWIZZLE_FREEDRENO : 0;
   ```
   На Bifrost v7 и Valhall `arch >= 10` (включая **Mali-G925, arch 12**) текстурный юнит **пропускает `border_color` через swizzle текстурного view / формата**!
   - Gallium State Tracker (в нашем случае `air_panfrost.c` напрямую, без Mesa `st/mesa`!) обязан при наличии `PIPE_QUIRK_TEXTURE_BORDER_COLOR_SWIZZLE_FREEDRENO` предварительно применить **обратный/прямой swizzle** или учитывать квирк. В обычном `st/mesa` (`st_atom_sampler.c` / `u_sampler.c`) Gallium сам корректирует `border_color` с учётом swizzle при привязке сэмплера к конкретному `sampler_view`.
   - **Но `air_panfrost.c` напрямую вызывает `pipe->create_sampler_state(pipe, &st)`!**
   - Что происходит на железе при `border_color = {0, 0, 0, 0}`:
     - Для формата `R8_UNORM` с дефолтным swizzle `R001` аппаратура берёт `border_color.r = 0`, `0`, `0`, `1` → **`(0, 0, 0, 1)` вместо `(0, 0, 0, 0)`!**
     - Для формата `RG8_UNORM` с дефолтным swizzle `RG01` аппаратура выдаёт **`(0, 0, 0, 1)` вместо `(0, 0, 0, 0)`!**
     - Для форматов без альфы (`BGRX8` / `RGB8` с `BGR1` / `RGB1`) аппаратура также подставляет `1.0` в альфу, но если текстура имеет альфа-swizzle `(0,0,0,R)` или `(R,R,R,G)`, то **до** фикса swizzle (и даже **после** фикса swizzle, если `border_color` не переswizzlен обратно под view swizzle в `bind_render_stage`!) аппаратура подставит `0` или `1` не из того компонента!
     - Например: пусть текстура `R8Unorm` имеет view swizzle `(0, 0, 0, R)` (маска альфы). Для `MTLSamplerAddressModeClampToZero` граница должна быть `(0,0,0,0)` — здесь `{0,0,0,0}` в `R` даст `0` в `A`. А вот для `MTLSamplerBorderColorOpaqueWhite` (`{1,1,1,1}`) или `OpaqueBlack` (`{0,0,0,1}`): при view swizzle `(0, 0, 0, R)` переданный `{0, 0, 0, 1}` даст `(0, 0, 0, 0)` вместо `(0, 0, 0, 1)`! И наоборот, без view swizzle `(R, G, B, A)` с форматом `R001` граница `{0,0,0,0}` превращается в **`(0, 0, 0, 1)` — чёрный непрозрачный бордюр** вокруг любого размытия (Gaussian blur в CoreAnimation семплирует за краем слоя через `ClampToZero`!) и скруглённых прямоугольников!

5. **Дополнительные баги в inline/constexpr сэмплерах (`air_panfrost.c:704-740`)**:
   В AIR (`nir_air.h`) constexpr-сэмплеры, зашитые прямо в шейдер (`inline_sampler_cso` в `air_panfrost.c:699-755`):
   - **Строки 704-708**: Если `a->address_mode[i] == AIR_SAMPLER_CLAMP_TO_BORDER && a->border_color != 0`, `inline_sampler_cso` **отказывает в компиляции всего шейдера** (`return NULL`, без поддержки `OpaqueBlack`/`OpaqueWhite`!).
   - **Строки 728-740**: `inline_sampler_cso` **не выставляет `min_lod`** (оставляет `0`) и **жёстко зашивает `.max_lod = 1000.0f`** вместо декодирования half-float `a->lod_min` и `a->lod_max` (хотя в `air_metal.c:3340-3420` `air_panfrost` уже умеет декодировать `lod_min`/`lod_max` через `_mesa_half_to_float`). Для многоуровневых blur-пирамид с ограничением мип-уровней через `lod_clamp` внутри шейдерного сэмплера это ломает выбор мип-уровня.

---

### Причина 3 (P1): `gl_FragCoord` / `[[position]]` без смещения `+0.5` центра пикселя

#### Доказательства из кода
1. В `air_to_nir.c:3872-3873`:
   ```c
   c->nir->info.fs.origin_upper_left = true;
   c->nir->info.fs.pixel_center_integer = false;
   ```
   Metal-шейдер (`[[position]]` во фрагментном шейдере) ожидает координаты центра пикселя `(x + 0.5, y + 0.5)` с началом в верхнем левом углу.
2. В `mesa-main/src/gallium/drivers/panfrost/pan_screen.c:825-826`:
   ```c
   caps->fs_coord_pixel_center_integer = dev->arch >= 6;
   caps->fs_coord_pixel_center_half_integer = dev->arch < 6;
   ```
   На Bifrost/Valhall (`arch >= 6`, включая Mali-G925 `arch 12`) аппаратура возвращает **целочисленные** координаты пикселя `(x, y)`.
3. В `mesa-main/src/compiler/nir/nir_lower_frag_coord_to_pixel_coord.c:16-20`:
   ```c
   /* frag_coord should already have pixel-center lowering applied with nir_lower_wpos_center */
   ...
   nir_def *xy = nir_u2f32(b, nir_load_pixel_coord(b));
   ```
   Комментарий в самой Mesa прямо предупреждает: перед `nir_lower_frag_coord_to_pixel_coord` **обязательно** должен запускаться `nir_lower_wpos_center`, иначе `+0.5` не добавится!
4. В `air_panfrost` (`components/metal/tools/mesa/air/nir_air.h:658-659`):
   ```c
   if (nir->info.stage == MESA_SHADER_FRAGMENT)
      NIR_PASS(_, nir, nir_lower_frag_coord_to_pixel_coord);
   ```
   Вызова `nir_lower_wpos_center(nir)` **нет**!
   *(Примечание: для `gl_SamplePosition` / `[[sample_id]]` / `nir_lower_wpos_center` при мультисэмплинге `nir_lower_wpos_center` при `fs.pixel_center_integer == false` на `sample_pos` может порождать `load_sample_pos` или для пиксельного центра `nir_fadd_imm(frag_coord.xy, 0.5)` — важно проверить/добавить `nir_intrinsic_load_pixel_coord` уже есть в `nir_air.h:575`, а `nir_lower_wpos_center` при `pixel_center_integer == false` для Gallium, где `fs_coord_pixel_center_integer = true`, просто добавляет `0.5f` к `xy` из `load_frag_coord` **до** его замены на `load_pixel_coord`! Проверено в `nir_lower_wpos_center.c`: `lower_wpos_center_block` добавляет `+0.5` к `xy` `load_frag_coord`.)*
5. **Следствие для UI**: Любые фрагментные шейдеры, использующие `[[position]]` (например, процедурные скругления углов/бордюров CoreAnimation, вычисление UV через `frag_coord / bounds`, 1-пиксельные разделители и градиенты), сдвинуты на **(-0.5, -0.5) пикселя**, что на краях сглаженных кнопок/рамок вызывает асимметричный антиалиасинг и подтекание тёмного края по левой/верхней границе.

---

### Причина 4 (P1): `rwa_texture_view` игнорирует `levels`/`slices` и не разделяет `_copiedFrom`

1. В `metal_driver.m:4219-4231`:
   ```objc
   if (levels.location != 0 || slices.location != 0) {
       RW_ONCE("a texture view starts past mip 0 or slice 0...");
   }
   if (levels.length != 0 && levels.length != _shape.mip_levels) {
       RW_ONCE("a texture view limits the mip range...");
   }
   ```
   В `air_panfrost.c:1599-1623` (`rwa_texture_view`) создаётся новый `struct rwa_texture`, который берет ссылку на `orig->res`, но:
   - полностью игнорирует `first_level`, `last_level`, `first_layer`, `last_layer` (всегда `0..last`);
   - копирует `t->shape` (размеры мипа 0, хотя вьюха на мип `L` должна иметь `u_minify(width, L)` и `mip_levels = levels.length`);
   - **не передаёт** в новую `HakiosMetalTexture` связь с `_copiedFrom` (`metal_driver.m:3160-3220`) — если родительская текстура была скопирована из `IOSurface` (как `'LA08'`), её дочерняя `newTextureView` не триггерит `copyFromSurface` / `writeBackToSurface`.

---

### Причина 5 (P2): `setBlendColorRed:green:blue:alpha:` — пустышка

В `metal_driver.m:6845-6855` `setBlendColorRed:green:blue:alpha:` ничего не делает. В `air_panfrost.c` нет вызова `pipe->set_blend_color(pipe, &bc)`. Если CoreAnimation или AppKit/UIKit-эффект использует `MTLBlendFactorBlendColor` / `MTLBlendFactorOneMinusBlendColor` / `MTLBlendFactorBlendAlpha`, фактор смешивания будет нулём (`0`), что зануляет выходной цвет до чёрного. (В `air_panfrost.c:2585-2615` эти факторы при этом разрешены в `blend_factor_from_metal`!)

---

## 3. Проверенные «чистые» узлы (Исключённые гипотезы)

Чтобы не тратить время на ложные гипотезы, ниже перечислены узлы, в которых багов **не обнаружено** при проверке исходного кода:

1. **Fixed-function blending и маппинг `MTLBlendFactor` (`metal_driver.m:2040-2090`, `air_panfrost.c:2585-2635`)**:
   - `MTLBlendFactor` enum в Apple SDK (`Zero=0, One=1, SourceColor=2, OneMinusSourceColor=3, SourceAlpha=4, OneMinusSourceAlpha=5, DestinationColor=6, OneMinusDestinationColor=7, DestinationAlpha=8, OneMinusDestinationAlpha=9, SourceAlphaSaturated=10, BlendColor=11, OneMinusBlendColor=12, BlendAlpha=13, OneMinusBlendAlpha=14`) точно совпадает с таблицей `blend_factor_from_metal` в `air_panfrost.c`.
   - `colorWriteMask` в Metal имеет биты `Red=8, Green=4, Blue=2, Alpha=1`; в `metal_driver.m:2077-2081` корректно выполняется разворот битов к Gallium `PIPE_MASK_R=1, G=2, B=4, A=8`.
   - `rwa_render_create` (`air_panfrost.c:3533-3570`) корректно выставляет `independent_blend_enable = 1`, `rgb_func`, `alpha_func`, `rgb_src_factor`, `rgb_dst_factor`, `alpha_src_factor`, `alpha_dst_factor`.
2. **`MTLPixelFormatA8Unorm` (формат 1)**:
   - В `mesa-main/src/panfrost/lib/pan_format.c:611` (`PAN_ARCH >= 9`): `FMT(A8_UNORM, RGBA8_UNORM, 000A, L, VTR___)` — корректный swizzle `000A` (если только не задан нестандартный `MTLTextureSwizzleChannels`).
3. **Clear color и `MTLLoadActionClear` (`metal_driver.m:6420-6500`, `air_panfrost.c:2111-2260, 3260-3465`)**:
   - По умолчанию `clearColor` в `MTLRenderPassColorAttachmentDescriptor` равен `(0,0,0,0)`.
   - `metal_driver.m` передаёт `clearColor` в `rwa_clear_pass_levels`; `clear_bound_fb` в `air_panfrost.c` корректно передаёт `union pipe_color_union` в `pipe->clear_render_target` / `pipe->clear`.
   - Замечание: если рендер-пасс использует только clear + FB fetch, `_clearMask` выставляется корректно.
4. **Framebuffer Fetch (`air.render_target` / `fb_both.ll`)**:
   - В `air_to_nir.c:3950-4030` и `nir_air.h` (проверено на `fb_both.ll` + `metal_render_api_test.m`) загрузка из colour attachment 0/1 мапится на `nir_intrinsic_load_output` / `fb_fetch`, а `air_panfrost.c` (`writes_depth`, `finfo`) выставляет корректную зависимость чтения.
5. **Отображение `MiniIOMobileFramebuffer.cpp` (`drawLayer` / `fb_yuv`)**:
   - В `MiniIOMobileFramebuffer.cpp` при одиночном opaque-слое 0 выполняется прямое копирование/масштабирование RGBX, а при наличии YUV-слоя под UI (`fb_yuv=1`, `MiniIOMobileFramebuffer.cpp:1730-1800`) верхний 4-байтный слой накладывается с корректным premultiplied alpha (`src + dst * (255 - a) / 255`). Причина чёрных краёв находится **внутри GPU-рендеринга Metal (`backboardd` / приложения)**, до передачи `IOSurface` в `MiniIOMobileFramebuffer`.

---

## 4. Предлагаемые патчи (Готовые к применению)

> ⚠️ Согласно правилам, исходники не модифицировались — ниже приведены точные изменения для внесения в `hakios-metal` и `hakios`.

### Патч A: Сквозная поддержка `MTLTextureSwizzleChannels` (`metal_driver.m` + `air_metal.h` + `air_panfrost.c`)

#### 1. Расширить `struct rwa_texture_shape` и `rwa_texture_view` в `air_metal.h`
В `components/metal/tools/mesa/air/air_metal.h`:
```c
/* Swizzle encoding matching MTLTextureSwizzle: 0=Zero, 1=One, 2=R, 3=G, 4=B, 5=A */
struct rwa_texture_swizzle {
   uint8_t r, g, b, a;
   uint8_t is_custom; /* 0 = identity (R,G,B,A), 1 = explicit swizzle */
};

/* В struct rwa_texture_shape добавить: */
struct rwa_texture_swizzle swizzle;
```
И расширить сигнатуру `rwa_texture_view(...)` (или добавить `rwa_texture_view_swizzled(...)` для ABI-совместимости) параметрами `first_level`, `level_count`, `first_slice`, `slice_count`, `const struct rwa_texture_swizzle *swizzle`.

#### 2. Конвертер swizzle и учет `PIPE_QUIRK_TEXTURE_BORDER_COLOR_SWIZZLE_FREEDRENO` в `air_panfrost.c`
В `components/metal/tools/mesa/air-panfrost/air_panfrost.c`:
```c
static enum pipe_swizzle
metal_to_pipe_swizzle(uint8_t s, enum pipe_swizzle def)
{
   switch (s) {
   case 0: return PIPE_SWIZZLE_0;
   case 1: return PIPE_SWIZZLE_1;
   case 2: return PIPE_SWIZZLE_X;
   case 3: return PIPE_SWIZZLE_Y;
   case 4: return PIPE_SWIZZLE_Z;
   case 5: return PIPE_SWIZZLE_W;
   default: return def;
   }
}

/* В texture_make() и rwa_texture_view():
 * Сначала получаем дефолтный swizzle для fmt->pipe из util_format_description(fmt->pipe):
 *   const struct util_format_description *desc = util_format_description(fmt->pipe);
 * Затем, если swizzle->is_custom, отображаем каждый логический канал Metal (R=X, G=Y, B=Z, A=W)
 * ЧЕРЕЗ desc->swizzle[]!
 * ВАЖНО: в pan_texture.c:1324 iview->swizzle применяется ПОСЛЕ формата mali_format!
 * Пример для BGRA8_UNORM (desc->swizzle = {Z, Y, X, W}) с Metal-swizzle (B, G, R, A):
 *   для pipe_swizzle_x (внутренний канал R) берём channel = desc->swizzle[0], и т.д.
 * Проще и точнее всего: для канала c in 0..3:
 *   enum pipe_swizzle ms = metal_to_pipe_swizzle(sw_arr[c], PIPE_SWIZZLE_X + c);
 *   if (ms <= PIPE_SWIZZLE_W)
 *      tmpl.swizzle_r/g/b/a = desc->swizzle[ms]; // композиция: view_swizzle(format_swizzle)
 *   else
 *      tmpl.swizzle_r/g/b/a = ms; // 0 или 1
 */
```
**Проверка композиции (почему нужна композиция с `desc->swizzle`):**
- Для `R8_UNORM`: `desc->swizzle = {X, 0, 0, 1}`. Если Metal запрашивает `(Zero, Zero, Zero, Red)`:
  - `r = 0`, `g = 0`, `b = 0`, `a = desc->swizzle[0 (Red)] = PIPE_SWIZZLE_X` → получаем `{0, 0, 0, X}`!
- Для `RG8_UNORM`: `desc->swizzle = {X, Y, 0, 1}`. Если Metal запрашивает `(Red, Red, Red, Green)`:
  - `r = desc->swizzle[0] = X`, `g = X`, `b = X`, `a = desc->swizzle[1] = Y` → `{X, X, X, Y}`!
- Для `BGRA8_UNORM`: `desc->swizzle = {Z, Y, X, W}` (т.к. hardware-формат `RGBA8`? Нет, в `pan_format.c` для `BGRA8_UNORM` используется `RGBA8_UNORM` + `BGRA` в `pan_format` или `desc->swizzle` Gallium). Давайте уточним: в `pan_texture.c:1324` `pan_translate_swizzle_4(iview->swizzle)` переводит `PIPE_SWIZZLE_*` напрямую в hardware swizzle **после** `mali_format` (`pan_format[pipe_fmt].hw` уже содержит перестановку B и R для `BGRA8_UNORM`, либо `desc->swizzle` = `{Z,Y,X,W}` компенсирует `RGBA8_UNORM` в Gallium!). Поэтому композиция `desc->swizzle[ms]` при использовании `u_sampler_view_default_template` (который сам выставляет `desc->swizzle`!) математически тождественна поведению `st/mesa` (`st_sampler_view.c`)!

#### 3. Передача `swizzle`, `levels`, `slices`, `_copiedFrom` в `metal_driver.m`
- В `HakiosMetalTexture` добавить поле `_swizzle` (`MTLTextureSwizzleChannels`), инициализировать в `initWithDescriptor:` из `[descriptor swizzle]`, а в `newTextureViewWithPixelFormat:textureType:levels:slices:swizzle:` сохранять переданный `swizzle` (комбинируя с `_swizzle` родителя: если у родителя был custom swizzle, прогонять новый через старый).
- Возвращать реальный `_swizzle` из `-(MTLTextureSwizzleChannels)swizzle` и упакованный `uint32_t` из `-(uint32_t)swizzleKey`.
- Передавать `levels` и `slices` в `rwa_texture_view_swizzled` и пробрасывать `_copiedFrom` родителя в созданную вьюху.
- В `drawable.m`: добавить `'LA08'` (если `RG8Unorm` с swizzle `(R,R,R,G)` может браться напрямую через `IOSurface`, либо оставить copy fallback, но обязательно поддержать `swizzle` на созданной текстуре!).

### Патч B: `borderColor` + квирк Mali arch 12 (`PIPE_QUIRK_TEXTURE_BORDER_COLOR_SWIZZLE_FREEDRENO`) + `inline_sampler_cso`

1. **В `metal_driver.m` (`newSamplerStateWithDescriptor:`)**:
   Читать `[descriptor borderColor]` (`0=TransparentBlack`, `1=OpaqueBlack`, `2=OpaqueWhite`) и передавать в `struct rwa_sampler_state.border_color`.
2. **В `air_panfrost.c` (`rwa_sampler_create` + `bind_render_stage`)**:
   - Недостаточно задать `st.border_color` один раз в `rwa_sampler_create`! Из-за `PIPE_QUIRK_TEXTURE_BORDER_COLOR_SWIZZLE_FREEDRENO` на Mali-G925 (`pan_screen.c:792`) порядок каналов `border_color` зависит от **view swizzle** привязанной текстуры (`sampler_view[i]->swizzle_*`)!
   - Если для простоты в `rwa_sampler_create` хранить желаемый цвет `{r, g, b, a}` (`{0,0,0,0}`, `{0,0,0,1}`, `{1,1,1,1}`) и адресацию `ClampToZero` vs `ClampToBorder`, то в `bind_render_stage` (при известной паре `(sampler, view)`):
     - Если `pipe->screen->get_param(screen, PIPE_CAP_TEXTURE_BORDER_COLOR_SWIZZLE)` (или квирк `PIPE_QUIRK_TEXTURE_BORDER_COLOR_SWIZZLE_FREEDRENO`) активен и используется `PIPE_TEX_WRAP_CLAMP_TO_BORDER`:
     - Применить к `border_color` обратный swizzle (как делает Mesa `util_format_unswizzle_border_color` / `st_atom_sampler.c`):
       Для каждого компонента `k in 0..3` в `view->swizzle`: если `view_swizzle[c] == PIPE_SWIZZLE_X + k`, то `hw_border[k] = desired_border[c]`. (И дополнительно учитывать случай, когда `view` имеет `PIPE_SWIZZLE_1` в альфе для `R8`/`RG8`/`BGRX8` с `ClampToZero` — для формата `R8_UNORM` или `RG8_UNORM` с дефолтным `R001`/`RG01` в альфе стоит `PIPE_SWIZZLE_1`, поэтому если Metal ожидает `ClampToZero` `(0,0,0,0)` на текстуре с `desc->swizzle[3] == PIPE_SWIZZLE_1`, драйверу нужно в `view` для `MTLSamplerAddressModeClampToZero` либо использовать альфу из hardware (невозможно для `R001`, если альфа не в памяти), либо перевести сэмплер/шейдер — но для `R8` с user-swizzle `(0,0,0,R)` `PIPE_SWIZZLE_X` стоит в альфе, и `{0,0,0,0}` даст `0` в альфе!).
     - Кэшировать варианты `pipe_sampler_state` по `(rwa_sampler*, swizzle_4b)` (обычно 1–3 варианта на сэмплер) прямо внутри `struct rwa_sampler`!
3. **В `air_panfrost.c` (`inline_sampler_cso`, строки 704-740)**:
   - Снять ограничение `a->border_color != 0` и заполнять `st.border_color` для `TransparentBlack(0)`, `OpaqueBlack(1)`, `OpaqueWhite(2)` (и учитывать view swizzle аналогично).
   - Выставлять `.min_lod = _mesa_half_to_float(a->lod_min)` и `.max_lod = _mesa_half_to_float(a->lod_max)` вместо `0.0f` и `1000.0f`!

### Патч C: Центр пикселя `+0.5` для `gl_FragCoord` / `[[position]]`

В `components/metal/tools/mesa/air/nir_air.h:658-659`:
```c
   if (nir->info.stage == MESA_SHADER_FRAGMENT) {
      NIR_PASS(_, nir, nir_lower_wpos_center);
      NIR_PASS(_, nir, nir_lower_frag_coord_to_pixel_coord);
   }
```
*(Перед включением проверить по `mesa-main/src/compiler/nir/nir_lower_wpos_center.c`, что при `nir->info.fs.pixel_center_integer == false` и отсутствии MSAA `nir_lower_wpos_center` заменяет `load_frag_coord` на `load_frag_coord + vec2(0.5, 0.5)`, а затем `nir_lower_frag_coord_to_pixel_coord` превращает `load_frag_coord` в `u2f32(load_pixel_coord)` — итого `vec2(u2f32(px), u2f32(py)) + (0.5, 0.5)`.)*

### Патч D: Реализовать `setBlendColorRed:green:blue:alpha:` (`metal_driver.m:6845`)

Сохранять `struct pipe_blend_color` (`float color[4]`) в `MTLRenderCommandEncoder` и прокидывать в `rwa_render_draw` / новый хелпер `rwa_set_blend_color`, вызывающий `pipe->set_blend_color(pipe, &bc)` перед `pipe->draw_vbo`.

---

## 5. Верификационные тесты для `metal_render_api_test.m` и `metal_ca_like_test.m`

Каждый тест проверяет конкретный баг побайтным чтением рендер-таргета `BGRA8Unorm` (4x4 или 16x16 пикселей, быстрый прогон на устройстве за миллисекунды):

1. **`testTextureSwizzleR8AndRG8Mask` (проверка Причины 1)**:
   - Создать текстуру `MTLPixelFormatRG8Unorm` (`4x4`) с данными `(L=0xff, A=0x00)` в левой половине и `(L=0xff, A=0xff)` в правой.
   - Создать `newTextureViewWithPixelFormat:MTLPixelFormatRG8Unorm ... swizzle:MTLTextureSwizzleChannelsMake(Red, Red, Red, Green)`.
   - Нарисовать квад в clear-цель `(0.2, 0.4, 0.8, 1.0)` с premultiplied blending (`One`, `OneMinusSourceAlpha`).
   - **Ожидаемо:** левая половина остаётся фоном `(0.2, 0.4, 0.8, 1.0)` (а не чёрной `(0,0,0,1)`!), правая становится `(1, 1, 1, 1)`.
   - Повторить для `MTLPixelFormatR8Unorm` со swizzle `(Zero, Zero, Zero, Red)` и `(One, One, One, Red)`.

2. **`testSamplerClampToZeroAndBorderColor` (проверка Причины 2)**:
   - Создать `MTLPixelFormatBGRA8Unorm` и `MTLPixelFormatRG8Unorm` (`4x4`) текстуры, залитые белым `(1,1,1,1)`.
   - Сэмплировать с UV `(-0.5, -0.5)` и `(1.5, 1.5)` через:
     - `MTLSamplerAddressModeClampToZero` → должно быть `(0, 0, 0, 0)` (никакой чёрной альфы `a=1`!).
     - `MTLSamplerAddressModeClampToBorderColor` с `MTLSamplerBorderColorOpaqueWhite` → должно быть `(1, 1, 1, 1)`.
     - `MTLSamplerAddressModeClampToBorderColor` с `MTLSamplerBorderColorOpaqueBlack` + `RG8` swizzle `(R,R,R,G)` → должно быть `(0, 0, 0, 1)`.
   - Отдельно проверить **constexpr-сэмплер в AIR** (`sampler s(address::clamp_to_zero, ...)` и `mip_filter::linear, min_lod_clamp(1.0), max_lod_clamp(2.0)`).

3. **`testFragCoordPixelCenter` (расширение `kN` в `metal_render_api_test.m`)**:
   - Отрисовать `4x4` квад, фрагментный шейдер записывает `float4(pos.x, pos.y, 0, 1)` (или `fract(pos.xy)`).
   - **Ожидаемо:** пиксель `(0, 0)` имеет `pos.xy == (0.5, 0.5)`, `fract(pos.xy) == (0.5, 0.5)` (сейчас `(0.0, 0.0)`!).

4. **`testTextureViewMipLevelAndSlice` (проверка Причины 4)**:
   - Создать `BGRA8Unorm` текстуру `8x8` с `mipLevelCount = 3`; залить мип 0 красным, мип 1 зелёным, мип 2 синим.
   - Создать `newTextureViewWithPixelFormat:... levels:NSMakeRange(1, 1) slices:NSMakeRange(0, 1)`.
   - Семплировать из view → должен прочитаться **зелёный**, а не красный.

5. **`testCALikeBlurAndRoundedShadow` (интеграционный тест в `metal_ca_like_test.m`)**:
   - Смоделировать проход CoreAnimation: нарисовать круг/скруглённую кнопку (маска `R8Unorm` с swizzle `(0,0,0,R)` + `ClampToZero` blur-проход с семплированием за край текстуры) поверх цветного фона.
   - Проверить все пиксели за границей тени/кнопки: цвет должен совпадать с фоном с допуском `<= 1/255`, никаких пикселей с `R=0, G=0, B=0` на границе!
