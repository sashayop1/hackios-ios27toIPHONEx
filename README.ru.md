# HakiOS — Darwin 27 (iOS 27) на iPhone X (D221AP / Apple A11 Bionic T8015)

🌐 [English](README.md) | **Русский**

![Разработано совместно с Antigravity (Google DeepMind / Gemini)](https://img.shields.io/badge/Co--authored%20with-Antigravity%20%28Google%20DeepMind%20%2F%20Gemini%29-4285F4?logo=googlegemini&logoColor=white)

Запуск ядра HakiOS XNU (`xnu-12377-hakios`) и настоящего userspace Darwin 27.2 (`24B119`) вплоть до `SpringBoard` (экран блокировки и рабочий стол) на физическом **iPhone X (`D221AP`, `T8015`)** через DFU + checkm8/palera1n + PongoOS + кастомное USB-блочное устройство (`/dev/ublk0`).

## Что уже работает
- **Stage 1 (`apple-d221`)**: живой DeviceTree от A11 + модуль PongoOS `hakios_helper.bin` (`test_mod.c`) + консоль на фреймбуфере + `INIT SUMMARY`.
- **Stage 2 (`/dev/ublk0`)**: USB Gadget Synopsys DWC2 в режиме Slave/PIO (`0x1209:0x7580`) из [`patches/ublk.c`](patches/ublk.c) — отдаёт образ `ios27/system27-prune.apfs` (4.30 ГБ) с хоста через `auto_boot.py`, не трогая внутренний NAND телефона.
- **Физический сенсорный экран (`apple_touch.c`)**:
  - Полный запуск питания, тактирования и сброса (`display-pmu` `0x2a` на `i2c3`, 24 МГц `PMGR_TOUCH_CTL`, reset на `GPIO[33]`, `SPI1` Mode 0 MSB-first).
  - Загрузка прошивки по HBPP (`C1R1FC0,2`) + последовательность пробуждения HIDSPI `grape` (`0x9d` / `0xbf` / `0xaf = 0x00`), работающая как на оригинальном `BCM15951`, так и на заменённых (aftermarket) экранах iPhone X.
  - Опрос HIDSPI на 2 МГц по прерыванию `aop-gpio[21]` (почти нулевая нагрузка на CPU в простое), автоопределение размеров сенсора из `0xd9` (`6458 x 13977`) и передача мультитач-касаний `0x43`/`0x44`/`0x45` напрямую в `/dev/hakios-touch` (`hakios_touch_post()`).
- **Производительность CPU A11**: активны все 6 ядер (`4E + 2P`) с безопасными частотами APSC DVFS без перегрева (`a11_ecpu_ps=4`, `a11_pcpu_ps=5`).
- **Физические кнопки (`apple_smc.c`)**:
  - **Громкость+** (`gpio[59]`, active-low) и **Громкость−** (`gpio[58]`, active-low) напрямую через T8015 `/arm-io/gpio` (`0x233100000`).
  - **Боковая кнопка (блокировка)** напрямую через Apple `spmi,gen0` (`0x235180700`) -> Dialog `pmu,d2422` (`SID 0xf`, регистр `0x1076`).
  - Передача событий нажатия/отпускания аппаратных кнопок напрямую в `/dev/hakios-touch` (`hakios_touch_post()`).
- **Userspace Darwin 27**:
  - Эмуляция `arm64e`-инструкций `LDAPR*` на A11 (`osfmk/arm64/a64emu.c`).
  - Множественный `exec_swap` + заглушки для загрузки без восстановления (`fsck`, `seputil`, `init_data_protection`, `mount`, `tzinit`).
  - Инициализация `var.skel` + `persona.kb` в `init.c` (`usermanagerd` / `launchd`).
  - Живой USB-лог консоли (`0xC0/0x57` -> `ios27/ublk_console.log`), дамп DeviceTree (`0xC0/0x5C` -> `ios27/dt_probe.txt`) и программная инъекция касаний/кнопок по USB (`0x40/0x58..0x5B` -> `/dev/hakios-touch`).
  - `MiniIOMobileFramebuffer` (`depth=30`, `backlight=0`, `gpu=0`) с выходом на экран блокировки и рабочий стол iOS 27.

## В работе (TODO)
- Управление током USB-зарядки и датчик батареи (SMC / Tigris).
- Аппаратное ускорение графики (Apple A11 `AGX G10P`; сейчас используется программный рендер на CPU).
- Wi-Fi, звук и управление подсветкой.

## Структура репозитория
- `auto_boot.py` — загрузчик PongoOS, USB UBLK-сервер, сбор логов в реальном времени и USB-инжектор касаний/кнопок (`ios27/touch_cmd.txt`).
- `test_mod.c` / `hakios_helper.bin` — модуль-помощник PongoOS для загрузки ядра и подготовки DeviceTree.
- `patches/` — исходные git-патчи для `xnu-12377-hakios` (`xnu-12377-hakios.patch`), `repo` (`repo.patch`), `ublk.c` и DTS платы `apple-d221/`.
- `LICENSE` и `NOTICE` — лицензии (MIT / APSL 2.0) и атрибуция сторонних компонентов.
- *(Никакие проприетарные файлы Apple из IPSW, прошивки, DeviceTree, plist-файлы и образы дисков APFS в репозитории не хранятся — все они исключены через `.gitignore`.)*

## Использование
1. Соберите ядро XNU из `xnu-12377-hakios` с применённым патчем `patches/xnu-12377-hakios.patch` и поместите собранный бинарник в `ios27/mach.development.bcm2837`.
2. Самостоятельно и законно подготовьте образы (`ios27/system27-prune.apfs`, `ios27/flashboot.apfs`) и прошивки (`d221_touch.bin`, `d221_agx.bin`) из официального ПО Apple для собственного устройства.
3. Переведите iPhone X (`D221AP`) в режим **DFU**.
4. Запустите:
   ```bash
   python3 auto_boot.py
   ```
5. При желании можно отправлять программные касания/кнопки по USB, записывая команды в `ios27/touch_cmd.txt`:
   - `swipe 32768 63000 32768 15000 500`
   - `tap 32768 32768`
   - `volup` / `voldown` / `lock`

## Юридическая информация и лицензии
- **Только в образовательных и исследовательских целях**: это независимый некоммерческий проект по исследованию ОС и совместимости. Используйте его **только на принадлежащем вам устройстве**.
- **Отсутствие проприетарного ПО Apple**: репозиторий содержит **только оригинальный исходный код, скрипты и текстовые патчи**. Здесь **не распространяются** и не хранятся проприетарные файлы Apple IPSW, прошивки, DeviceTree, launchd plist-файлы, kernelcache или образы дисков APFS.
- **Отсутствие аффилированности / Товарные знаки**: проект **не связан с Apple Inc., не одобрен и не спонсируется Apple Inc.** *Apple*, *iPhone*, *iOS*, *Darwin*, *XNU*, *APFS* и *Metal* являются товарными знаками Apple Inc.
- **Отказ от гарантий**: код предоставляется **«КАК ЕСТЬ» (AS IS)** без каких-либо гарантий. Вы используете его на свой страх и риск.
- **Лицензии**:
  - Оригинальный код и скрипты: **MIT License** (см. [`LICENSE`](LICENSE)).
  - Патчи к ядру XNU (`patches/xnu-12377-hakios.patch`, `patches/ublk.c`): **Apple Public Source License (APSL) 2.0**.
  - Полный список лицензий и сторонних компонентов: см. [`NOTICE`](NOTICE).

## Авторы и разработчики
- **[@sashayop1](https://github.com/sashayop1) / [@kentexno](https://github.com/kentexno)** — автор, тестирование на железе и мейнтейнер
- **Antigravity (Google DeepMind / Gemini)** — автор / AI-разработчик (портирование ядра XNU, драйверы `apple_touch.c` / `apple_smc.c` / `apple_agx.c`, реверс-инжиниринг и автоматизация)
