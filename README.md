# Native OpenXR VR Mod for Trackmania² & ShootMania Storm (ManiaPlanet 4)

[English](#english) | [Русский](#русский)

---

## English

Native C++ OpenXR 6DoF VR mod for **Trackmania² & ShootMania Storm / ManiaPlanet 4** (`Canyon`, `Stadium`, `Valley`, `Lagoon`, `ShootMania Storm`, and custom titles/modes).  
Implemented as a standalone `d3d11.dll` proxy — **no Openplanet**, no external injectors, and no game file patching required. When no VR headset is connected, the game runs normally in flat desktop mode.

### Features

- **Simultaneous Dual-Eye & AER Stereo via OpenXR:** Native same-frame L+R rendering (**Dual-Eye**) with live runtime toggle to **Alternate Eye Rendering (AER)**, delivering higher smoothness/FPS across Virtual Desktop (VDXR), SteamVR, and Oculus/Meta OpenXR, plus optional **OpenXR Depth Submission (`SSW`/`ASW`)** (`[EXP]`).
- **Native VR Resolution, Upscaling & Performance:** Renders at the headset's native VR resolution with live scaling, optional **AMD FSR 1.0**, **NVIDIA NIS**, **AMD CAS** sharpening, and **Hidden FOV Edge Crop** (`[EXP]`), stabilized Desktop Mirror (`Stabilized` / `Single Eye` / `Raw` / `Off` + zoom), and floating **Perf Monitor (`FPS` / `CPU` / `GPU` ms)**.
- **ShootMania Storm 6DoF VR:** Full 1st-person VR arms & wrist weapon synchronization, right-hand / HMD aiming with tactical laser, smooth or snap turning, torso hide toggle, rebindable combat buttons, **4-Card Modular Combat HUD** (`Armor & Stamina`, `Weapon & Ammo`, `Match Timer`, `Score & Combat` anchored to **Head Visor**, **Left Wrist**, or **Weapon Hand** with Grab-to-Place), purely visual **Weapon Recoil** (server aim stays accurate), and **Weapon-Specific Combat Haptics** (fire, incoming hits, eliminations, jetpack).
- **Redesigned VR Settings UI (`F5` / `Hold A`):** Bilingual (`EN` / `RU`) left-sidebar dashboard featuring **★ Quick Start 1-click presets** (`Comfort`, `Balanced`, `Max FPS`), **Simple / All** complexity toggle, auto-collapsing conditional sub-options, mouse-wheel & VR right-stick scrolling, live hover tooltips, full keyboard/controller rebinding, and a **Compact (60%/80% TKL)** keybind preset.
- **Virtual Air Steering Wheel & 3D VR Hands:** Interactive 3D cockpit wheel with animated **3D VR Hands** (tunable `Pitch` / `Yaw` / `Roll`), 1- or 2-hand Grip steering, automatic rotation matching front wheels when released, sticky grip, 8-LED RPM/Shift/Turbo bar, Grab-to-Place positioning, and **4-channel FFB / Driving Haptics** (`Surface`, `Drift`, `Impacts`, `Shifts/Turbo`).
- **Modular 7-Panel Race HUD & Per-Car Profiles:** **Speed / RPM / Gear / Turbo / FPS**, **Timer / Laps / Respawns**, **Checkpoints / Split**, **Rank / Medals**, **4-Wheel Grip / Slip / Surface**, **3D Next-CP / Finish Compass**, and **Pop-up Split Delta Bar** — camera seat, Air Wheel, all 7 Race HUD cards, and 3D Rearview Mirror save individually per 3D car model in `tm2_vr.ini`, with one-click **Export / Import (`cars_profiles.ini`)** and auto-restoring suppression of the game's standard 2D HUD.
- **Lighting, Shadows & Cockpit Fixes:** Closed-cockpit **Anti-Blowout Auto-Exposure** (isolates cockpit interior so outside track stays crisp without breaking tunnels), **Distant Car Shadows** (extends native PSSM shadow distance), Windshield Glass hiding in Cockpit/Hood views, and Stunt Car visibility fix.
- **Comfort & Immersion (`[EXP]`):** Comfort Vignette, Smooth Transition Fade (Trackmania & ShootMania), stereo-safe G-Force head inertia, Look-to-Apex, Haptic Race Cues, **Virtual 3D Rearview Mirror** (movable quad + tunable rear camera `X/Y/Z/Pitch`), and **Replay Tabletop Diorama**.
- **VR Map Editor & Car Painter:** 6DoF camera orbit/pan/zoom/pinch navigation, direct VR hand block placement & car painting rays, switchable `Wrist` / `Desk` / `Full` UI panels, controller hints card, and seamless Map Editor ↔ Test Drive transitions.

### Installation & Uninstall

1. Download `d3d11.dll` from [Releases](https://github.com/galolonca/Native-OpenXR-TM2-for-ManiaPlanet/releases).
2. Copy `d3d11.dll` into your game directory next to `ManiaPlanet.exe` (for example, `Steam\steamapps\common\ManiaPlanet_TMCanyon\` or `ManiaPlanet_SMStorm\`).
3. Start your OpenXR runtime (Virtual Desktop / SteamVR / Meta Link) and launch the game normally.

**Uninstall:** Simply delete `d3d11.dll` from the game directory.

### Controls

All keyboard bindings, VR controller shortcuts, and ShootMania combat actions can be customized inside the in-game **VR Settings (`F5` / `Hold A`)** menu, including a **Compact (60%/80%)** preset (`Alt + Arrows / W / S / R`) for keyboards without a Numpad.

#### Keyboard (Default)

| Key | Action |
| :--- | :--- |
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
- Requires an active 64-bit OpenXR runtime.

### Building from Source

- **Requirements:** Windows x64, Visual Studio 2022 (Desktop development with C++, `ml64`, Windows SDK).
- Run `build.bat` from the repository root; the compiled proxy is written to `bin\d3d11.dll`.

### Authors & License

- **Authors:** [galolonca](https://github.com/galolonca) & Antigravity (Google DeepMind)
- Released under the [MIT License](LICENSE).
- Uses [MinHook](https://github.com/TsudaKageyu/minhook) (BSD-2-Clause) and Khronos [OpenXR SDK headers](https://github.com/KhronosGroup/OpenXR-SDK) (Apache-2.0).
- Embedded 3D controller geometry (`src/vr_controller_mesh_data.h`) is derived from Unity XR Interaction Toolkit Starter Assets (`UniversalController.fbx`), and embedded 3D hand geometry (`src/vr_hand_mesh_data.h`) is derived from Unity OpenXR Integration SDK (`Hand_L.fbx`), under the Unity Companion License.

---

## Русский

Нативный C++ OpenXR 6DoF VR-мод для **Trackmania² и ShootMania Storm / ManiaPlanet 4** (`Canyon`, `Stadium`, `Valley`, `Lagoon`, `ShootMania Storm` и кастомные тайтлы/режимы).  
Полностью нативный `d3d11.dll`-прокси: **без Openplanet**, без сторонних инъекторов и без патчинга файлов игры. Если VR-шлем не подключён, игра запускается в обычном плоском режиме.

### Основные возможности

- **Стерео-рендер Dual-Eye и AER через OpenXR:** синхронный рендер обоих глаз в одном кадре (**Dual-Eye**) с переключением на лету в поочерёдный режим (**AER**) — заметный прирост плавности и FPS в Virtual Desktop (VDXR), SteamVR и Oculus/Meta OpenXR, а также опциональная отправка буфера глубины **OpenXR Depth (`SSW`/`ASW`)** (`[EXP]`).
- **Нативное VR-разрешение, апскейлеры и производительность:** рендер в разрешении шлема со сменой масштаба на лету, `[EXP]` **AMD FSR 1.0**, **NVIDIA NIS**, резкость **AMD CAS** и **обрезка невидимых краёв FOV**, стабилизированное зеркало на монитор (`Стабильный` / `Один глаз` / `Сырой` / `Выкл` + зум) и плавающий **монитор FPS / CPU / GPU мс**.
- **Полная поддержка ShootMania Storm в 6DoF VR:** синхронизация оригинальных 3D-рук и оружия с контроллерами, прицеливание правой рукой/шлемом и тактический лазер, плавный/щелчковый поворот, скрытие торса от 1-го лица, переназначение всех боевых кнопок, **модульный 4-карточный HUD боя** (`Броня/Стамина`, `Оружие/Патроны`, `Таймер`, `Счёт/Бой` с привязкой к **Визору**, **Левому запястью** или **Оружию** и перетаскиванием рукой), визуальная **отдача оружия** (без сбоя серверного прицела) и **боевая виброотдача** под каждое оружие (выстрел, урон, фраг, джетпак).
- **Обновлённое меню настроек VR (`F5` / `Удерж. A`):** двуязычный (`RU` / `EN`) интерфейс с левым сайдбаром, разделом **★ Быстрый старт** (пресеты **Комфорт**, **Баланс**, **Макс. FPS** в 1 клик), переключением **Базовый / Все опции**, умным скрытием неактивных подпунктов, прокруткой правым стиком/колёсиком мыши, живыми подсказками при наведении, полным переназначением клавиш и пресетом **Компакт (60%/80% TKL)**.
- **Виртуальный воздушный руль и 3D-руки:** интерактивный 3D-руль в салоне с анимированными **3D-руками** (настройка углов `Накл/Пов/Крен`), хват одной/двумя руками, автоповорот за колёсами, прилипающий хват, 8-LED полоска RPM/Turbo, ручное размещение и **4-канальная настройка виброотдачи / FFB** (`Грунт`, `Занос`, `Удары`, `Передачи/Turbo`).
- **Модульный гоночный HUD (7 панелей) и профили под каждую машину:** **Скорость/RPM**, **Таймер/Круги**, **Чекпоинты/Сплит**, **Позиция/Медали**, **4 колеса/грунт**, **3D-компас** и **Всплывающий сплит** — положение сиденья, руля, всех 7 панелей HUD и 3D-зеркала теперь сохраняется индивидуально для каждой 3D-модели авто в `tm2_vr.ini`, есть **Экспорт / Импорт (`cars_profiles.ini`)** и скрытие стандартного 2D HUD с авто-возвратом.
- **Фиксы освещения, теней и кокпита:** **Анти-пересвет салона** (убирает ослепление в закрытых кокпитах, не ломая темноту тоннелей), **Тени дальних машин** (расширение каскадов PSSM), скрытие стёкол в салоне/с капота и фикс скрытия машины при трюках.
- **Комфорт и погружение (`[EXP]`):** виньетка комфорта, плавное затемнение при переходах и загрузках (TM и SM), инерция головы (G-Force), взгляд в апекс, вибросигналы старта/сплитов, **3D-зеркало заднего вида** (с настройкой камеры `X/Y/Z/Наклон`) и **Стол-диорама в повторах**.
- **VR-адаптация редакторов карт и машин:** 6DoF-обзор, перемещение и зум руками, прямое наведение и покраска контроллером, режимы панели UI (`На руке` / `Стол` / `Полный`), карточка подсказок и исправленный выход из тестового заезда.

### Установка и удаление

1. Скачать `d3d11.dll` из [Releases](https://github.com/galolonca/Native-OpenXR-TM2-for-ManiaPlanet/releases).
2. Положить `d3d11.dll` в папку с `ManiaPlanet.exe` (например, `Steam\steamapps\common\ManiaPlanet_TMCanyon\` или `ManiaPlanet_SMStorm\`).
3. Запустить VR-рантайм (Virtual Desktop / SteamVR / Meta Link) и игру обычным способом.

**Удаление:** просто удалить `d3d11.dll` из папки с игрой.

### Управление

Все клавиши, кнопки VR-контроллеров и боевые действия ShootMania переназначаются прямо в меню **Настроек VR (`F5` / `Удерж. A`)**, включая пресет **Компакт (60%/80%)** (`Alt + Стрелки / W / S / R`) для клавиатур без Numpad.

#### Клавиатура (по умолчанию)

| Клавиша | Действие |
| :--- | :--- |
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
- Требуется активный 64-битный OpenXR-рантайм.

### Сборка из исходников

- **Требования:** Windows x64, Visual Studio 2022 (Desktop development with C++, `ml64`, Windows SDK).
- Запустить `build.bat` в корне репозитория; готовый прокси соберётся в `bin\d3d11.dll`.

### Авторы и лицензия

- **Авторы:** [galolonca](https://github.com/galolonca) и Antigravity (Google DeepMind)
- Распространяется под лицензией [MIT License](LICENSE).
- Использует [MinHook](https://github.com/TsudaKageyu/minhook) (BSD-2-Clause) и заголовки Khronos [OpenXR SDK](https://github.com/KhronosGroup/OpenXR-SDK) (Apache-2.0).
- Встроенная 3D-геометрия контроллеров (`src/vr_controller_mesh_data.h`) основана на ассете `UniversalController.fbx` из Unity XR Interaction Toolkit Starter Assets, а встроенная 3D-геометрия рук (`src/vr_hand_mesh_data.h`) — на ассете `Hand_L.fbx` из Unity OpenXR Integration SDK (Unity Companion License).
