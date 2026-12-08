# TFOC-VR Multiplayer Modding SDK — Полное руководство (RU)

Добро пожаловать в **TFOC-VR Multiplayer Modding SDK** — официальный набор инструментов для создания **кастомных 3D-карт (из Blender)**, **игровых режимов** и **3D-аттачментов персонажей** для мультиплеера *Transformers: Fall of Cybertron VR* (поддерживает и **VR**, и плоский режим **`-flat`**).

---

## 1. Архитектура и структура SDK

В TFOC-VR есть два дополняющих друг друга уровня моддинга:
1. **Быстрый D3D9 SDK (`BinariesVR\Mods\<mod_id>\`)** — лёгкие моды из Blender / `.obj` + `.png` + `mod.ini`. Работают поверх любой базовой карты без перепаковки UE3-архивов, рендерятся в настоящем стерео-VR и `-flat` с проверкой Z-буфера, поддерживают AABB-коллизии, джамппады, пикапы, правила физики и 3D-аттачменты на костях.
2. **Нативные UE3-карты (`TransGame\CookedPC\MP_*_BASE_m.xxx` / `ESC_*_BASE_m.xxx`)** — полноценные пакеты UE3 `Ver 846/181`. Любые добавленные `MP_*_BASE_m.xxx` и `ESC_*_BASE_m.xxx` автоматически обнаруживаются игрой в меню выбора карт (см. также инструментарий портирования в `_vrmod/tools/twfc_port/`).

### Структура папки `sdk/`
```text
sdk/
├── blender/
│   └── tfoc_vr_blender_addon.py   # Плагин для Blender 3.x / 4.x (вкладка TFOC-VR SDK)
├── tools/
│   └── tfoc_sdk.py                # CLI-утилита (Python 3 stdlib, без pip-зависимостей)
├── tfoc-sdk.bat                   # Быстрый запуск CLI в Windows
├── examples/
│   ├── cybertron_sky_arena/       # Пример 1: 3D-карта из Blender с джамппадами и коллизиями
│   ├── lowgrav_instagib/          # Пример 2: кастомный режим (гравитация, скорость, прыжок)
│   └── cyber_crown_titan/         # Пример 3: 3D-аттачменты на костях (корона + крылья)
├── GUIDE_RU.md                    # Это руководство
└── README.md                      # Краткая документация (EN)
```

Все установленные SDK-моды игра автоматически сканирует при старте (и по команде `sdk refresh`) в папке:
`<Папка игры>\BinariesVR\Mods\<mod_id>\mod.ini`

---

## 2. Создание и экспорт карты из Blender (3.0 – 4.x)

### Шаг 1. Установка аддона
1. Откройте **Blender** → `Edit` → `Preferences` → `Add-ons` → `Install...`.
2. Выберите `sdk\blender\tfoc_vr_blender_addon.py` и включите **TFOC-VR Multiplayer Modding SDK**.
3. В 3D Viewport нажмите **`N`** и откройте вкладку **`TFOC-VR SDK`**.

### Шаг 2. Масштаб и система координат
- Нажмите **`Setup TFOC Scale & References`**.
- Масштаб мира TFOC-VR: **1 метр в Blender = 200 Unreal Units (UU)**.
- В сцену добавятся каркасные референсы (не экспортируются благодаря префиксу `REF_`):
  - `REF_Hunter_1.8m` — рост обычного кибертронца.
  - `REF_Bruticus_5.6m` — рост Брутикуса.
- Ось **Z** направлена вверх. При экспорте аддон автоматически конвертирует правую систему координат Blender в левую UE3 (`Y = -Y` и разворот обхода треугольников), экспортирует активный UV-слой (`vt`) и копирует привязанную PNG/BMP-текстуру материала в папку мода с записью `Texture=...` в `mod.ini`.

### Шаг 3. Геометрия, текстуры и маркеры
1. Смоделируйте арену. Для текстуры используйте PNG или BMP (рекомендуется степень двойки: `256x256`, `512x512`, `1024x1024`), подключённый через `Image Texture` в материале.
2. Кнопками на панели **`TFOC-VR SDK`** расставьте Empty-маркеры:
   - **`+ Spawn`** (`SPAWN_01`, `SPAWN_02`, ...) — точки появления игроков.
   - **`+ Boss`** (`BOSS_01`) — точка спавна Брутикуса.
   - **`+ JumpPad`** (`JUMPPAD_01`) — джамппады (подбрасывают игрока).
   - **`+ Health`** (`PICKUP_HEALTH_01`) / **`+ Ammo`** (`PICKUP_AMMO_01`) — точки аптечек и патронов.
   - Меши с префиксом `COLLIDER_*` экспортируются только как невидимые AABB-коллизии.

### Шаг 4. Экспорт в игру
1. Укажите `Mod ID` (латиницей без пробелов), `Name (RU)`, `Name (EN)` и карту-донор (`BasePkg`, например `MP_Tempest_BASE_m`).
2. Проверьте путь `Mods Folder` (`...\BinariesVR\Mods`) и нажмите **`Export TFOC-VR Mod`**.

### Альтернатива: импорт любого `.obj` через CLI
Если модель создана в Maya, 3ds Max, MagicaVoxel или TrenchBroom:
```bat
tfoc-sdk.bat import-obj my_arena.obj --id my_arena --type map --scale 200 --out "..\..\BinariesVR\Mods"
```
CLI автоматически инвертирует ось Y у вершин (`v`) и нормалей (`vn`), разворачивает грани и генерирует `mod.ini`.

---

## 3. Полный справочник `mod.ini`

### Секция `[Mod]` (обязательна для всех типов)
| Ключ | Описание |
|---|---|
| `Id` | Уникальный идентификатор мода (латиница, цифры, `_`). |
| `Type` | Тип мода: `map`, `mode`, `character` или `pack`. |
| `NameRu` / `NameEn` | Отображаемое название на русском и английском. |
| `Author` / `Version` | Автор и версия (например `1.0`). |
| `DescriptionRu` / `DescriptionEn` | Описание мода. |

### Карты (`Type=map`)
- **`[Map]`**:
  - `BasePkg` — базовая карта-донор UE3 (например `MP_Tempest_BASE_m`).
  - `Mesh` — путь к `.obj` относительно папки мода (`arena.obj`).
  - `Texture` — опциональный `.png` / `.bmp` файл диффузной текстуры.
  - `ArenaOffset` — смещение арены в мире UE3 (`X Y Z` в UU).
  - `ScaleUU` — масштаб вершин `.obj` (по умолчанию `200.0`).
  - `GravityZ` — гравитация карты (`-2940` = стандарт; применяется к `GravityScale`, если нет переопределения из `mode`).
  - `KillZ` — высота респавна на `[Spawn.0]` при падении (относительно `ArenaOffset.Z`).
- **`[Spawn.0]` .. `[Spawn.31]`**: `Pos=X Y Z` — точки спавна (относительно `ArenaOffset`).
- **`[BossSpawn.0]` .. `[BossSpawn.31]`**: `Pos=X Y Z` — точки спавна босса.
- **`[Collider.0]` .. `[Collider.31]`**: `Min=X Y Z`, `Max=X Y Z` — AABB-коллизии пола/стен (поддержка ходьбы по платформам и выталкивания из стен).
- **`[JumpPad.0]` .. `[JumpPad.31]`**: `Pos=X Y Z`, `Radius=160`, `Vel=VX VY VZ` — джамппады с кулдауном 0.6 с.
- **`[Pickup.0]` .. `[Pickup.31]`**: `Pos=X Y Z`, `Kind=health|overshield|ammo`, `RespawnSec=15` — подбираемые пикапы (восстановление здоровья для `health`/`overshield`, таймер респавна).

### Режимы (`Type=mode`)
- **`[Mode]`**: `Tag=LGINSTA` — короткий тег режима.
- **`[Rules]`**:
  - **Активно применяются в рантайме (`SdkTick`)**: `GravityScale` (1.0 = стандарт), `SpeedMul`, `JumpMul`, `PawnScale` (масштаб персонажей `DrawScale`).
  - **Парсятся / зарезервированы под расширение**: `HealthMul`, `ShieldMul`, `DamageMul`, `Instagib`, `HudBannerRu`, `HudBannerEn`.

### Персонажи и 3D-аттачменты (`Type=character`)
- **`[Character]`**:
  - `Scale` — масштаб персонажа (`DrawScale`, применяется в рантайме, если не переопределён режимом).
  - `Chassis`, `DonorPkg`, `Health`, `Speed` — метаданные/зарезервированы.
- **`[Attach.0]` .. `[Attach.31]`**:
  - `Mesh` — файл `.obj` (обязателен).
  - `Texture` — опциональный `.png` / `.bmp`.
  - `Bone` — имя кости скелета TFOC (`C_Head_XB`, `C_Spine02_XB`, `C_Spine03_XB`, `L_Arm04_Hand_XB`, `R_Arm04_Hand_XB` и др.).
  - `Offset=X Y Z` — смещение в UU относительно кости.
  - `Rot=Pitch Yaw Roll` — поворот в градусах.
  - `Scale` — масштаб аттачмента (если меш в метрах из Blender — `200.0`, если уже в UU — `1.0`).

Посмотреть список 17 встроенных игровых шасси и их донор-пакетов:
```bat
tfoc-sdk.bat list-chassis
```

---

## 4. Команды CLI (`tfoc-sdk.bat`), упаковка и мультиплеер

```bat
tfoc-sdk.bat init <map|mode|character> <mod_id> [--out DIR]
tfoc-sdk.bat import-obj <file.obj> --id <mod_id> --type <map|character> [--scale 200] [--base MP_Tempest_BASE_m] [--out DIR]
tfoc-sdk.bat validate <mod_dir>
tfoc-sdk.bat pack <mod_dir> [--out file.tfocmod]
tfoc-sdk.bat install <file.tfocmod> [--mods-dir BinariesVR\Mods]
tfoc-sdk.bat list-chassis
```

- **Хэш контента (FNV-1a 32-bit):** вычисляется одинаково в `tfoc-sdk.bat validate` и в игре (`mod.ini` + `Map.Mesh` + все `Attach.0..31` меши) и используется для проверки совместимости хоста и клиентов.
- **Браузер серверов:** серверы с активным модом получают бейдж **`[MOD:<id>]`** и фильтр **`МОДЫ: ВСЕ / НЕТ / ДА`**; клиенты без нужного мода видят предупреждение **`[НЕТ МОДА]`**.
- **Сетевая синхронизация (`TVRS`):** хост рассылает активный `mapMod`/`modeMod`, клиенты автоматически активируют установленный мод при совпадении ID.
- **Отладочные команды (через `BinariesVR\tfocvr_cmd.txt`):**
  - `sdk status` / `sdk list` — список найденных модов, их хэши и активные слоты (`activeMap`, `activeMode`, `activeChar`).
  - `sdk refresh` — пересканировать `BinariesVR\Mods\`.
  - `sdk load <mod_id>` — активировать мод (`map`, `mode` или `character`).
  - `sdk tp` — телепортировать локального персонажа на `[Spawn.0]` активной SDK-карты.
  - `sdk unload` — выгрузить все активные SDK-моды.
