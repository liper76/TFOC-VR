# TFOC-VR Multiplayer Modding SDK — Полное руководство (RU)

Добро пожаловать в **TFOC-VR Multiplayer Modding SDK** — официальный набор инструментов для создания **кастомных 3D-карт (из Blender)**, **игровых режимов** и **персонажей / 3D-аттачментов** для мультиплеера *Transformers: Fall of Cybertron VR* (поддерживает и VR, и плоский режим `-flat`).

---

## 1. Структура SDK

```
sdk/
├── blender/
│   └── tfoc_vr_blender_addon.py   # Плагин для Blender 3.x / 4.x (вкладка TFOC-VR SDK)
├── tools/
│   └── tfoc_sdk.py                # CLI-утилита (init, import-obj, validate, pack, install, list-chassis)
├── tfoc-sdk.bat                   # Быстрый запуск CLI в Windows
├── examples/
│   ├── cybertron_sky_arena/       # Пример 1: кастомная 3D-карта из Blender с джамппадами и коллизиями
│   ├── lowgrav_instagib/          # Пример 2: кастомный режим (низкая гравитация + инстагиб)
│   └── cyber_crown_titan/         # Пример 3: 3D-аттачменты персонажа (корона на голове + крылья)
├── GUIDE_RU.md                    # Это руководство
└── README.md                      # Краткая документация на английском
```

Все установленные моды игра автоматически находит в папке:
`<Папка игры>\BinariesVR\Mods\<mod_id>\mod.ini`

---

## 2. Как создать и импортировать карту из Blender

### Шаг 1. Установка аддона в Blender (3.0 – 4.x)
1. Откройте **Blender** → `Edit` → `Preferences` → `Add-ons` → `Install...`.
2. Выберите файл `sdk\blender\tfoc_vr_blender_addon.py` и включите галочку **TFOC-VR Multiplayer Modding SDK**.
3. В окне 3D Viewport нажмите **`N`** и откройте вкладку **`TFOC-VR SDK`**.

### Шаг 2. Настройка масштаба и координат
- Нажмите **`Setup TFOC Scale & References`**.
- Масштаб TFOC-VR: **1 метр в Blender = 200 Unreal Units (UU)**.
- В сцену автоматически добавятся каркасные референсы:
  - `REF_Hunter_1.8m` — рост обычного кибертронца (охотника).
  - `REF_Bruticus_5.6m` — рост Брутикуса.
- Ось **Z** направлена вверх (как в Blender). При экспорте аддон сам конвертирует правую систему координат Blender в левую систему UE3 (`Y = -Y` и разворот нормалей треугольников).

### Шаг 3. Моделирование арены и расстановка объектов
1. Смоделируйте полы, рампы, укрытия и платформы. Для текстуры назначьте PNG-файл (`arena.png`, степень двойки: `256x256`, `512x512`, `1024x1024`).
2. Кнопками на панели **`TFOC-VR SDK`** расставьте игровые маркеры (Empty-объекты):
   - **`+ Spawn`** (`SPAWN_01`, `SPAWN_02`...) — точки появления игроков.
   - **`+ Boss`** (`BOSS_01`) — точка спавна Брутикуса.
   - **`+ JumpPad`** (`JUMPPAD_01`) — трамплины/джамппады (подбрасывают игрока).
   - **`+ Pickup`** (`PICKUP_HEALTH_01`, `PICKUP_AMMO_01`) — точки аптечек и патронов.
   - Объекты с именем `COLLIDER_*` экспортируются только как невидимые физические коллизии (AABB), не рисуясь на экране.

### Шаг 4. Экспорт прямо в игру
1. Укажите `Mod ID` (латиницей, например `my_cybertron_arena`), названия `Name (RU)` / `Name (EN)` и базовую карту-донор (`MP_Tempest_BASE_m` или `MP_Array_BASE_m`).
2. Проверьте путь `Mods Folder` (`...\BinariesVR\Mods`) и нажмите **`Export TFOC-VR Mod`**.
3. Аддон создаст папку `BinariesVR\Mods\<mod_id>\` с файлами `arena.obj` и `mod.ini` (включая все спавны, джамппады и коллизии).

### Альтернатива: импорт любого `.obj` через CLI
Если вы моделируете в Maya, 3ds Max, MagicaVoxel или TrenchBroom:
```bat
tfoc-sdk.bat import-obj my_arena.obj --id my_arena --type map --scale 200 --out "..\..\BinariesVR\Mods"
```

---

## 3. Создание кастомного игрового режима

Создайте шаблон командой:
```bat
tfoc-sdk.bat init mode my_super_mode --out "..\..\BinariesVR\Mods"
```

В файле `mod.ini` настройте секцию `[Rules]`:
```ini
[Mod]
Id=lowgrav_instagib
Type=mode
NameRu=Низкая Гравитация: Инстагиб
NameEn=Low-Gravity Instagib
Version=1.0

[Mode]
Tag=LGINSTA

[Rules]
GravityScale=0.35   ; 1.0 = стандарт, 0.35 = лунная гравитация
SpeedMul=1.35       ; множитель скорости бега
JumpMul=1.45        ; множитель высоты прыжка
DamageMul=8.0       ; множитель урона
PawnScale=1.0       ; масштаб персонажей (0.5 .. 3.0)
Instagib=1          ; 1 = режим мгновенного уничтожения
```

---

## 4. Создание кастомного персонажа и 3D-аттачментов

Вы можете прикреплять свои 3D-модели из Blender (шлемы, короны, крылья, наплечники, мечи) к **любой кости скелета** персонажа!
Основные кости роботов TFOC:
- `C_Head_XB` — голова
- `C_Spine02_XB` / `C_Spine03_XB` — спина / грудь
- `L_Arm04_Hand_XB` / `R_Arm04_Hand_XB` — левая / правая кисть

Пример `mod.ini` (см. `examples/cyber_crown_titan/`):
```ini
[Mod]
Id=cyber_crown_titan
Type=character
NameRu=Кибертронская Корона и Крылья
NameEn=Cybertronian Crown & Wings

[Attach.0]
Mesh=crown.obj
Texture=crown.png
Bone=C_Head_XB
Offset=0 0 24
Scale=1.0
```
Посмотреть список всех 39 встроенных шасси из игры (`Bruticus`, `Grimlock`, `OptimusPrime`, `Megatron`, `StarScream` и др.):
```bat
tfoc-sdk.bat list-chassis
```

---

## 5. Проверка, упаковка `.tfocmod` и мультиплеер

1. **Валидация мода** (проверяет манифест, меши, спавны и вычисляет хэш):
   ```bat
   tfoc-sdk.bat validate "examples\cybertron_sky_arena"
   ```
2. **Упаковка в архив `.tfocmod`** для передачи друзьям:
   ```bat
   tfoc-sdk.bat pack "examples\cybertron_sky_arena"
   ```
3. **Установка чужого мода**:
   ```bat
   tfoc-sdk.bat install cybertron_sky_arena.tfocmod
   ```
4. **Запуск и тестирование в игре**:
   - В браузере серверов серверы с модами автоматически получают бейдж **`[MOD:<id>]`** и фильтр **`МОДЫ: ВСЕ / НЕТ / ДА`**.
   - Клиенты без нужного мода увидят предупреждение **`[НЕТ МОДА]`** вместо вылета.
   - При подключении хост автоматически синхронизирует активный мод (`TVRS`) со всеми клиентами, а кастомные 3D-меши рендерятся в стерео-VR и в плоском режиме с полной проверкой Z-буфера.
   - Консольные команды для быстрой отладки (через `tfocvr_cmd.txt`): `sdk list`, `sdk load cybertron_sky_arena`, `sdk tp`, `sdk unload`.
