# Native OpenXR VR Mod for Trackmania² & ShootMania Storm (ManiaPlanet 4)

[English](#english) | [Русский](#русский)

---

## English

Native C++ OpenXR 6DoF VR mod for **Trackmania² & ShootMania Storm / ManiaPlanet 4** (`Canyon`, `Stadium`, `Valley`, `Lagoon`, `ShootMania Storm`, and custom titles/modes).  
Implemented as a standalone `d3d11.dll` proxy — **no Openplanet**, no external injectors, and no game file patching required. When no VR headset is connected, the game runs in flat desktop mode with full access to the in-game `F5` settings menu, integrated **TM-Vibrant-Shaders**, **Hardware RTX (DXR 1.1)**, and **3D Voxel GI**.

### Features

- **Integrated TM-Vibrant-Shaders (TMVS) — Single `d3d11.dll`:** Built-in ManiaPlanet shader suite featuring 15+ visual presets, dynamic weather with 12 embedded ambient sounds (rain, wind, thunder), custom skies (`Black Hole`, `Aurora`, `Starry Night`, `Ring`), volumetric car headlights, PCSS soft shadows, water clarity/caustics/foam, map-author TMVS looks, VR safety gates (`[EXP]`), and a unified **`Shaders (TMVS)`** tab inside the `F5` menu with live per-pass GPU timing.
- **Hardware RTX (DXR Tier 1.1) & Non-RT 3D Voxel GI:** Unified lighting engine selector — **Standard (TMVS)**, **3D Voxel GI** (works on GPUs without RT cores), and **Hardware RTX (DXR 1.1 RayQuery)** — automatically disabling overlapping screen-space TMVS passes to avoid conflicts and boost FPS. Captures live 3D world geometry (instanced track meshes, alpha-cutout foliage/fences, skinned dynamic car proxy, 3D emissive lights) with a **360° textured reflection atlas**, **toroidal 3D World Radiance Cache** multi-bounce GI, **360° RT water reflections** (with Beer-Lambert clarity), **8×8 reflection tile compaction**, **Eye 0→Eye 1 stereo reprojection** (GI/shadows/AO/rough reflections) for higher Dual-Eye VR FPS, selectable **Reflection Quality** (`Low` / `Medium` / `High`), **Visual Style Presets** (`Classic`, `Photorealism (AgX)`, `Cinema / Neon (AgX)`), per-mode saved lighting with **Random harmonious look** mode, and automatic GPU/VRAM cleanup when switching modes.
- **Simultaneous Dual-Eye & AER Stereo via OpenXR:** Native same-frame L+R rendering (**Dual-Eye**) with live runtime toggle to **Alternate Eye Rendering (AER)**, delivering higher smoothness/FPS across Virtual Desktop (VDXR), SteamVR, and Oculus/Meta OpenXR, plus optional **OpenXR Depth Submission (`SSW`/`ASW`)** (`[EXP]`).
- **Native VR Resolution, Upscaling & Performance:** Renders at the headset's native VR resolution with live scaling, optional **AMD FSR 1.0**, **NVIDIA NIS**, **AMD CAS** sharpening, and **Hidden FOV Edge Crop** (`[EXP]`), stabilized Desktop Mirror (`Stabilized` / `Single Eye` / `Raw` / `Off` + zoom), and floating **Perf Monitor (`FPS` / `CPU` / `GPU` ms)**.
- **ShootMania Storm 6DoF VR:** Full 1st-person VR arms & wrist weapon synchronization, right-hand / HMD aiming with tactical laser, smooth or snap turning, torso hide toggle, rebindable combat buttons, **4-Card Modular Combat HUD** (`Armor & Stamina`, `Weapon & Ammo`, `Match Timer`, `Score & Combat` anchored to **Head Visor**, **Left Wrist**, or **Weapon Hand** with Grab-to-Place), **3D Directional Hit Indicator & Hitmarker**, purely visual **Weapon Recoil** (server aim stays accurate), and **Weapon-Specific Combat Haptics** (fire, incoming hits, eliminations, jetpack).
- **Redesigned VR Settings UI (`F5` / `Hold A`):** Bilingual (`EN` / `RU`) left-sidebar dashboard featuring an updated **★ Quick Start** onboarding & 1-click presets (`Comfort`, `Balanced`, `Max FPS`), **Simple / All** complexity toggle, auto-collapsing conditional sub-options, mouse-wheel & VR right-stick scrolling, live hover tooltips, full keyboard/controller rebinding, and a **Compact (60%/80% TKL)** keybind preset.
- **Virtual Air Steering Wheel & 3D VR Hands:** Interactive 3D cockpit wheel with animated **3D VR Hands** (tunable `Pitch` / `Yaw` / `Roll`), 1- or 2-hand Grip steering, automatic rotation matching front wheels when released, sticky grip, 8-LED RPM/Shift/Turbo bar, Grab-to-Place positioning, and **4-channel FFB / Driving Haptics** (`Surface`, `Drift`, `Impacts`, `Shifts/Turbo`).
- **Modular 7-Panel Race HUD, Chat HUD & Per-Car Profiles:** **Speed / RPM / Gear / Turbo / FPS**, **Timer / Laps / Respawns**, **Checkpoints / Split**, **Rank / Medals**, **4-Wheel Grip / Slip / Surface**, **3D Next-CP / Finish Compass**, and **Pop-up Split Delta Bar**, plus a **Custom 3D VR Chat HUD** (auto-fade, Grab-to-Place, and **Peek HUD**) — camera seat, Air Wheel, all 7 Race HUD cards, and 3D Rearview Mirror save individually per 3D car model in `tm2_vr.ini`, with one-click **Export / Import (`cars_profiles.ini`)** and auto-restoring suppression of the game's standard 2D HUD.
- **Lighting, Shadows & Cockpit Fixes:** Closed-cockpit **Anti-Blowout Auto-Exposure** (isolates cockpit interior so outside track stays crisp without breaking tunnels), **Distant Car Shadows** (extends native PSSM shadow distance), Windshield Glass hiding in Cockpit/Hood views, and Stunt Car visibility fix.
- **Comfort & Immersion (`[EXP]`):** Comfort Vignette, Smooth Transition Fade (Trackmania & ShootMania), stereo-safe G-Force head inertia, Look-to-Apex, adaptive horizon, steering curve (`steerNonLinearity` / `steerCap`), curved Cinema screen (`screenCurveDeg`), Haptic Race Cues, **VR Photo Mode** (`F4` clean PNG capture without UI), **Mixed Reality Passthrough Window** (wheel/keyboard cutout), **Virtual 3D Rearview Mirror** (movable quad + tunable rear camera `X/Y/Z/Pitch`), and **Replay Tabletop Diorama**.
- **VR Map Editor & Car Painter:** 6DoF camera orbit/pan/zoom/pinch navigation, direct VR hand block placement & car painting rays, switchable `Wrist` / `Desk` / `Full` UI panels, controller hints card, and seamless Map Editor ↔ Test Drive transitions.

### Installation & Uninstall

1. Download `d3d11.dll` from [Releases](https://github.com/galolonca/Native-OpenXR-TM2-SM-Storm-for-ManiaPlanet/releases).
2. Copy `d3d11.dll` into your game directory next to `ManiaPlanet.exe` (for example, `Steam\steamapps\common\ManiaPlanet_TMCanyon\` or `ManiaPlanet_SMStorm\`).
3. Start your OpenXR runtime (Virtual Desktop / SteamVR / Meta Link) and launch the game normally.

**Uninstall:** Simply delete `d3d11.dll` from the game directory.

### Controls

All keyboard bindings, VR controller shortcuts, and ShootMania combat actions can be customized inside the in-game **VR Settings (`F5` / `Hold A`)** menu, including a **Compact (60%/80%)** preset (`Alt + Arrows / W / S / R`) for keyboards without a Numpad. `F5` also opens the settings overlay in flat desktop mode so you can configure TMVS shaders, RTX/Voxel GI, skies, and presets without a headset.

#### Keyboard (Default)

| Key | Action |
| :--- | :--- |
| `F4` | Clean VR Photo Mode PNG capture (no UI) |
| `F5` | Open / close in-game VR Settings menu |
| `F6` | Cycle VR resolution (`1.0x` → `1.25x` → `0.85x` → Desktop) |
| `F7` | Toggle Cockpit ↔ Game Cam Default |
| `F8` | Recenter VR pose, menu, and HUD |
| `F9` | Toggle `Auto (6DoF + UI)` ↔ `Quad (Cinema)` mode |
| `F10` | Cycle camera presets (`LHD` → `RHD` → `Center` → `Hood` → `Default`) |
| `F11` | Cycle horizon lock (`0%` / `35%` / `70%` / `100%`) |
| `F12` | Toggle Race HUD anchor (`Cockpit-Fixed` ↔ `Head-Locked`) |
| `Numpad 4 / 6` | Shift camera left / right |
| `Numpad 8 / 2` | Shift camera up / down |
| `Numpad + / -` | Shift camera forward / backward |
| `Numpad 5` | Reset camera offset for current preset |

#### VR Controllers (Default)

| Context & Input | Action |
| :--- | :--- |
| **Anytime:** `Hold A` (`0.35s`, `Tap = A`) | Open / close VR Settings menu (customizable in **Controllers**) |
| **Menu / Settings:** Laser + `R-Stick` / Mouse Wheel | Point & click UI, scroll long settings pages |
| **Trackmania:** Left Stick or `Grip` Air Wheel | Steer (Thumbstick or 1/2-hand 3D cockpit wheel with 3D hands) |
| **Trackmania:** `R-Trig` / `L-Trig` & `R-Stick` | Accelerate / Brake & D-Pad |
| **Trackmania:** `L3` / `Y` / `R3` | Recenter / `Cockpit` ↔ `Default Cam` / Cycle preset (customizable) |
| **ShootMania:** `L-Stick` / `R-Stick` / `R-Hand` | Move / Turn (Smooth or Snap) / Aim 3D weapon & laser |
| **ShootMania:** `R-Trig` / `L-Trig` / `A` / `Grips` / `B` / `X` | Fire / Jetpack-Action / Jump / Skill Slots 1–4 (all rebindable) |
| **Map Editor:** `L/R-Stick`, `1 Grip`, `2 Grips` | Move / Orbit, Drag World, Pinch Zoom (`R3` cycles UI mode) |
| **Map Editor:** `R-Trig` / `L-Trig`, `A/B`, `X/Y` | Place / Delete, Rotate / Test Drive, Undo / Redo |
| **Car Painter:** `R-Trig` / `L-Trig`, `A/B`, `X/Y` | Spray / Roll `+90°`, Symmetry / Picker, Undo / Redo (`1/2 Grips` Orbit/Zoom) |

### Requirements & Compatibility

- Tested on Steam **ManiaPlanet 4 (`x64`, `2019.11.19.1850`)** + Virtual Desktop (OpenXR).
- Requires an active 64-bit OpenXR runtime for VR mode (flat desktop mode works without a headset).
- **Hardware RTX (DXR)** requires a DirectX 12 GPU supporting **DXR Tier 1.1**. **Standard (TMVS)** and **3D Voxel GI** run on GPUs without hardware RT cores.

### Building from Source

- **Requirements:** Windows x64, Visual Studio 2022 (Desktop development with C++, `ml64`), **Windows 10/11 SDK (`fxc.exe`, `dxc.exe`, `rc.exe`)**, and PowerShell (automatically invoked via `build_tmvs.ps1`).
- Run `build.bat` from the repository root; the compiled single-file proxy is written to `bin\d3d11.dll`.

### Authors & License

- **Authors:** [galolonca](https://github.com/galolonca) & Antigravity (Google DeepMind)
- Released under the [MIT License](LICENSE).
- Incorporates the ManiaPlanet Direct3D 11 core of [TM Vibrant Shaders](https://github.com/cheatoskar/TM-Vibrant-Shaders) (MIT License, Copyright (c) 2026 Oskar / cheatoskar). See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for bundled components (SMAA, AMD FSR 1 / CAS, FXAA, minimp3, stb, and CC0 weather audio).
- Uses [MinHook](https://github.com/TsudaKageyu/minhook) (BSD-2-Clause) and Khronos [OpenXR SDK headers](https://github.com/KhronosGroup/OpenXR-SDK) (Apache-2.0).
- Embedded 3D controller geometry (`src/vr_controller_mesh_data.h`) is derived from Unity XR Interaction Toolkit Starter Assets (`UniversalController.fbx`), and embedded 3D hand geometry (`src/vr_hand_mesh_data.h`) is derived from Unity OpenXR Integration SDK (`Hand_L.fbx`), under the Unity Companion License.

---

## Русский

Нативный C++ OpenXR 6DoF VR-мод для **Trackmania² и ShootMania Storm / ManiaPlanet 4** (`Canyon`, `Stadium`, `Valley`, `Lagoon`, `ShootMania Storm` и кастомные тайтлы/режимы).  
Полностью нативный `d3d11.dll`-прокси: **без Openplanet**, без сторонних инъекторов и без патчинга файлов игры. Если VR-шлем не подключён, игра запускается в обычном плоском режиме с доступом к меню настроек `F5`, встроенным шейдерам **TM-Vibrant-Shaders**, **Hardware RTX (DXR 1.1)** и **3D Voxel GI**.

### Основные возможности

- **Встроенные шейдеры TM-Vibrant-Shaders (TMVS) — один файл `d3d11.dll`:** более 15 визуальных пресетов, динамическая погода с 12 встроенными звуками окружения (дождь, ветер, гром), кастомные скайбоксы (`Black Hole`, `Aurora`, `Starry Night`, `Ring`), объёмные фары машин, мягкие тени PCSS, прозрачность/каустика/пена воды, поддержка шейдеров авторов карт, фильтры безопасности для VR (`[EXP]`) и единая вкладка **`Шейдеры (TMVS)`** в меню `F5` с живым замером GPU по проходам.
- **Hardware RTX (DXR Tier 1.1) и 3D Voxel GI (без RT-ядер):** единый переключатель движка освещения — **Стандарт (TMVS)**, **3D Voxel GI** (работает на видеокартах без RT-ядер) и **Hardware RTX (DXR 1.1 RayQuery)** — с автоотключением дублирующих экранных проходов TMVS для исключения конфликтов и прироста FPS. Захват реальной 3D-сцены (инстансинг трасс, альфа-вырезы листвы/сеток, анимированный 3D-кузов авто, 3D-источники света), **360° текстурированный атлас отражений**, **тороидальный 3D World Radiance Cache** для многократного GI-отскока, **360° RT-отражения воды** (поглощение Бера–Ламберта), **компактизация тайлов отражений 8×8**, **стерео-репроекция Eye 0→Eye 1** (GI/тени/AO/шероховатые отражения) для высокого Dual-Eye VR FPS, выбор **качества отражений** (`Low` / `Medium` / `High`), **визуальные стили** (`Классика`, `Фотореализм (AgX)`, `Кино / Неон (AgX)`), сохранение освещения под каждый режим + **режим случайного гармоничного пресета**, и автоматическая очистка VRAM при смене режимов.
- **Стерео-рендер Dual-Eye и AER через OpenXR:** синхронный рендер обоих глаз в одном кадре (**Dual-Eye**) с переключением на лету в поочерёдный режим (**AER**) — заметный прирост плавности и FPS в Virtual Desktop (VDXR), SteamVR и Oculus/Meta OpenXR, а также опциональная отправка буфера глубины **OpenXR Depth (`SSW`/`ASW`)** (`[EXP]`).
- **Нативное VR-разрешение, апскейлеры и производительность:** рендер в разрешении шлема со сменой масштаба на лету, `[EXP]` **AMD FSR 1.0**, **NVIDIA NIS**, резкость **AMD CAS** и **обрезка невидимых краёв FOV**, стабилизированное зеркало на монитор (`Стабильный` / `Один глаз` / `Сырой` / `Выкл` + зум) и плавающий **монитор FPS / CPU / GPU мс**.
- **Полная поддержка ShootMania Storm в 6DoF VR:** синхронизация оригинальных 3D-рук и оружия с контроллерами, прицеливание правой рукой/шлемом и тактический лазер, плавный/щелчковый поворот, скрытие торса от 1-го лица, переназначение всех боевых кнопок, **модульный 4-карточный HUD боя** (`Броня/Стамина`, `Оружие/Патроны`, `Таймер`, `Счёт/Бой` с привязкой к **Визору**, **Левому запястью** или **Оружию** и перетаскиванием рукой), **3D-индикатор направления попадания и хитмаркер**, визуальная **отдача оружия** (без сбоя серверного прицела) и **боевая виброотдача** под каждое оружие (выстрел, урон, фраг, джетпак).
- **Обновлённое меню настроек VR (`F5` / `Удерж. A`):** двуязычный (`RU` / `EN`) интерфейс с левым сайдбаром, обновлённым разделом **★ Быстрый старт** (пресеты **Комфорт**, **Баланс**, **Макс. FPS** в 1 клик), переключением **Базовый / Все опции**, умным скрытием неактивных подпунктов, прокруткой правым стиком/колёсиком мыши, живыми подсказками при наведении, полным переназначением клавиш и пресетом **Компакт (60%/80% TKL)**.
- **Виртуальный воздушный руль и 3D-руки:** интерактивный 3D-руль в салоне с анимированными **3D-руками** (настройка углов `Накл/Пов/Крен`), хват одной/двумя руками, автоповорот за колёсами, прилипающий хват, 8-LED полоска RPM/Turbo, ручное размещение и **4-канальная настройка виброотдачи / FFB** (`Грунт`, `Занос`, `Удары`, `Передачи/Turbo`).
- **Модульный гоночный HUD (7 панелей), HUD чата и профили под каждую машину:** **Скорость/RPM**, **Таймер/Круги**, **Чекпоинты/Сплит**, **Позиция/Медали**, **4 колеса/грунт**, **3D-компас** и **Всплывающий сплит**, а также **кастомный 3D VR HUD чата** (авто-скрытие, перетаскивание рукой и **Peek HUD**) — положение сиденья, руля, всех 7 панелей HUD и 3D-зеркала теперь сохраняется индивидуально для каждой 3D-модели авто в `tm2_vr.ini`, есть **Экспорт / Импорт (`cars_profiles.ini`)** и скрытие стандартного 2D HUD с авто-возвратом.
- **Фиксы освещения, теней и кокпита:** **Анти-пересвет салона** (убирает ослепление в закрытых кокпитах, не ломая темноту тоннелей), **Тени дальних машин** (расширение каскадов PSSM), скрытие стёкол в салоне/с капота и фикс скрытия машины при трюках.
- **Комфорт и погружение (`[EXP]`):** виньетка комфорта, плавное затемнение при переходах и загрузках (TM и SM), инерция головы (G-Force), взгляд в апекс, адаптивный горизонт, кривая руля (`steerNonLinearity` / `steerCap`), изогнутый киноэкран (`screenCurveDeg`), вибросигналы старта/сплитов, **VR-фоторежим** (`F4` — чистый PNG без UI), **окно Mixed Reality Passthrough** (вырез под руль/клавиатуру), **3D-зеркало заднего вида** (с настройкой камеры `X/Y/Z/Наклон`) и **Стол-диорама в повторах**.
- **VR-адаптация редакторов карт и машин:** 6DoF-обзор, перемещение и зум руками, прямое наведение и покраска контроллером, режимы панели UI (`На руке` / `Стол` / `Полный`), карточка подсказок и исправленный выход из тестового заезда.

### Установка и удаление

1. Скачать `d3d11.dll` из [Releases](https://github.com/galolonca/Native-OpenXR-TM2-SM-Storm-for-ManiaPlanet/releases).
2. Положить `d3d11.dll` в папку с `ManiaPlanet.exe` (например, `Steam\steamapps\common\ManiaPlanet_TMCanyon\` или `ManiaPlanet_SMStorm\`).
3. Запустить VR-рантайм (Virtual Desktop / SteamVR / Meta Link) и игру обычным способом.

**Удаление:** просто удалить `d3d11.dll` из папки с игрой.

### Управление

Все клавиши, кнопки VR-контроллеров и боевые действия ShootMania переназначаются прямо в меню **Настроек VR (`F5` / `Удерж. A`)**, включая пресет **Компакт (60%/80%)** (`Alt + Стрелки / W / S / R`) для клавиатур без Numpad. В обычном плоском режиме (без шлема) клавиша `F5` также открывает меню настроек для управления шейдерами TMVS, RTX/Voxel GI, скайбоксами и пресетами.

#### Клавиатура (по умолчанию)

| Клавиша | Действие |
| :--- | :--- |
| `F4` | Чистый скриншот VR-фоторежима в PNG (без UI) |
| `F5` | Открыть / закрыть меню настроек VR |
| `F6` | Цикл VR-разрешения (`1.0x` → `1.25x` → `0.85x` → Desktop) |
| `F7` | Переключение `Салон` ↔ `Стандартная камера` |
| `F8` | Рецентрирование позы VR, меню и HUD |
| `F9` | Переключение `Auto (6DoF + UI)` ↔ `Quad (киноэкран)` |
| `F10` | Переключение пресетов камеры (`LHD` → `RHD` → `Center` → `Hood` → `Default`) |
| `F11` | Цикл фиксации горизонта (`0%` / `35%` / `70%` / `100%`) |
| `F12` | Переключение якоря 2D HUD (`В кабине` ↔ `За взглядом`) |
| `Numpad 4 / 6` | Сдвиг камеры влево / вправо |
| `Numpad 8 / 2` | Сдвиг камеры вверх / вниз |
| `Numpad + / -` | Сдвиг камеры вперёд / назад |
| `Numpad 5` | Сброс смещения камеры для текущего пресета |

#### VR-контроллеры (по умолчанию)

| Режим и ввод | Действие |
| :--- | :--- |
| **Всегда:** `Удерж. A` (`0.35с`, клик = `A`) | Открыть / закрыть меню настроек VR (настраивается в **Контроллеры**) |
| **Меню / Настройки:** Лазер + `П.Стик` / Колесо мыши | Клик по интерфейсу и прокрутка длинных списков |
| **Trackmania:** Левый стик или `Grip` возд. руля | Руль (стик или 3D-руль в салоне с 3D-руками) |
| **Trackmania:** `П.Курок` / `Л.Курок` и `П.Стик` | Газ / Тормоз и D-Pad |
| **Trackmania:** `L3` / `Y` / `R3` | Рецентр / `Салон` ↔ `Стандарт` / Смена пресета (настраивается) |
| **ShootMania:** `Л.Стик` / `П.Стик` / `П.Рука` | Ходьба / Поворот (плавный/щелчки) / Прицел 3D-оружия и лазера |
| **ShootMania:** `П/Л Курок`, `A`, `Grip`, `B`, `X` | Стрельба / Джетпак / Прыжок / Слоты 1–4 (все переназначаются) |
| **Редактор карт:** `Стики`, `1 Grip`, `2 Grips` | Движение / орбита, тащить сцену, зум руками (`R3` — режим UI) |
| **Редактор карт:** `П/Л Курок`, `A/B`, `X/Y` | Ставить / удалить, поворот / тест-драйв, отмена / повтор |
| **Редактор авто:** `П/Л Курок`, `A/B`, `X/Y` | Красить / поворот `+90°`, симметрия / пипетка, отмена / повтор (`1/2 Grips` — орбита/зум) |

### Требования и совместимость

- Протестировано на Steam-версии **ManiaPlanet 4 (`x64`, `2019.11.19.1850`)** + Virtual Desktop (OpenXR).
- Для VR-режима требуется активный 64-битный OpenXR-рантайм (в плоском режиме игра работает без шлема).
- Для **Hardware RTX (DXR)** нужна видеокарта DirectX 12 с поддержкой **DXR Tier 1.1**. Режимы **Стандарт (TMVS)** и **3D Voxel GI** работают на видеокартах без аппаратных RT-ядер.

### Сборка из исходников

- **Требования:** Windows x64, Visual Studio 2022 (Desktop development with C++, `ml64`), **Windows 10/11 SDK (`fxc.exe`, `dxc.exe`, `rc.exe`)** и PowerShell (вызывается автоматически через `build_tmvs.ps1`).
- Запустить `build.bat` в корне репозитория; готовый однофайловый прокси соберётся в `bin\d3d11.dll`.

### Авторы и лицензия

- **Авторы:** [galolonca](https://github.com/galolonca) и Antigravity (Google DeepMind)
- Распространяется под лицензией [MIT License](LICENSE).
- Включает ядро Direct3D 11 для ManiaPlanet из проекта [TM Vibrant Shaders](https://github.com/cheatoskar/TM-Vibrant-Shaders) (MIT License, Copyright (c) 2026 Oskar / cheatoskar). См. [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) для списка встроенных компонентов (SMAA, AMD FSR 1 / CAS, FXAA, minimp3, stb и CC0-аудио погоды).
- Использует [MinHook](https://github.com/TsudaKageyu/minhook) (BSD-2-Clause) и заголовки Khronos [OpenXR SDK](https://github.com/KhronosGroup/OpenXR-SDK) (Apache-2.0).
- Встроенная 3D-геометрия контроллеров (`src/vr_controller_mesh_data.h`) основана на ассете `UniversalController.fbx` из Unity XR Interaction Toolkit Starter Assets, а встроенная 3D-геометрия рук (`src/vr_hand_mesh_data.h`) — на ассете `Hand_L.fbx` из Unity OpenXR Integration SDK (Unity Companion License).
