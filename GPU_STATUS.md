# Сводка по графике HakiOS (Apple A11 `AGX G10P` / `T8015`, iPhone X)

## Что уже сделано

### 1. Инициализация GPU и прошивки в ядре (`xnu-12377-hakios/bsd/dev/board/apple_agx.c`)
- Подняты питание (`PMGR` / Fender), ARM32-прошивка `gfx-kf` (`d221_agx.bin` по протоколу RTKit), MMU (UAT) и все 3 ядра GPU.
- Устранена проблема кеш-когерентности между ARM64 и ARM32 (`RegionC` и `PipeRings` переведены в uncached).

### 2. Аппаратный Compute (`CL0`, `ch=2`) и Metal Compute
- Найден нативный G10P-опкод остановки шейдера `stop` (`0x66, 0x00`), на физическом iPhone X выполнен реальный AGX ISA compute-шейдер (`G10P compute self-test: done=1 out=0x42424242`).
- В `HakiosMetal.bundle` (`repo/components/metal/plugin/src/`) и `apple_agx_gpu_submit()` подключён протокол `'AGXC'` — `metal_probe` компилирует и исполняет compute-шейдеры CoreAnimation на GPU без крашей и MMU-фолтов.

### 3. Компилятор 3D-шейдеров (`agx_compiler.cpp`) и стабильность системных процессов
- Добавлена поддержка `VERTEX`/`FRAGMENT` I/O, текстур и понижений NIR для Apple AGX.
- `backboardd`, `SpringBoard` и `iconservicesagent` работают с `HakiosMetalDevice`; `backboardd` без крашей компилирует 40+ 3D-пайплайнов CoreAnimation в нативный AGX ISA.

### 4. 3D-конвейер в ядре (Фаза 5.3 — в процессе)
- **Канал `TA0` (`ch=0`, Vertex/VDM) — ЗАВЕРШЁН (`done=1`, 0 крашей):**
  - Настроен PM Free List (`16` страниц `0x100008000..0x100017fff`, `fl_base=0x100007000` в `ta_ctx+0x1c/+0x28/+0x44`), исправлены регистры `StartTA`, и расшифрована структура завершения `ta_item + 0x548` (устранён крэш `PC=0x068e8`).
  - На физическом iPhone X `TA0` стабильно выполняется без ошибок: `done=1 stamp=0x2468ace0 ch0=1/1 flt=00000000:00000000 hw_ta=1->11 pm=10:0:0` (`0 crashes`).
- **Канал `3D0` (`ch=1`, Fragment/ISP) — в работе:**
  - Расшифрованы `Start3D (0x24)`, `RunFragment` completion notify (`d3_item + 0x8d8`), включены все 64 слота MMU TTBR0 (`RegionC + 0x9150/+0x9154`), настроены PM FSTACK/MSTACK/VHEAP и `BIF_PM_CAT_BASE`, загружен тестовый USC `clear_pipeline` (`out3d`).
  - `3D0` запускается без крэшей прошивки (`0 crashes`), ISP реально читает `tvb_tilemap` (`0x100004000`) и `tvb_heapmeta` (`0x100005800`), поднимает `hw_3d=2` и `16060=1`, но упирается в PM-фолт `IPFn` (`0c043a1d`) на пустом `tvb_tilemap` (требуется реальный `VDM_INDEX_LIST` / генерация `tvb_tilemap` со стороны `TA0`).

---

## Что ещё нужно сделать

1. **Дожать `3D0` (`ch=1`) + первый аппаратный 3D-рендер в ядре (Фазы 5.3b / 5.4):**
   - Добавить минимальный VDM draw call (`VDM_INDEX_LIST` + vertex/fragment шейдер) в `TA0`, чтобы `TE` (Tiling Engine) сгенерировал валидный `tvb_tilemap` для `3D0`, и довести `3D0` до `done=1`, `out3d=0x3d3d3d3d`, `flt=0` с записью пикселей в целевой буфер.
2. **Подключить 3D-рендер в `HakiosMetal.bundle` (Фаза 6):**
   - Реализовать нативный G10P 3D-энкодер (`VDM + PPP + ISP + USC`) в `render.cpp` / `command.cpp` и обработку 3D-сабмитов в `apple_agx_gpu_submit()`, после чего `backboardd` и `SpringBoard` начнут отрисовывать интерфейс силами GPU.
