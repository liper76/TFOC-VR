# TFOC-VR

VR-мод для **Transformers: Fall of Cybertron** (Steam, 2012) в разработке. Это перенос мода
[TWFC-VR](https://github.com/liper76/TWFC-VR) для War for Cybertron.

[English version](README.md)

## Состояние

Ранняя версия, проверена только на тестовом рантайме OpenXR (MockXR), в настоящем шлеме ещё нет.

Работает: стерео-3D с отслеживанием головы, вид от первого лица с телом и руками (IK), прицеливание правым контроллером (кольцо прицела на луче),
VR-контроллеры вместо геймпада, HUD игры на панели перед вами, меню и ролики на виртуальном экране,
колесо оружия у правой руки (держать B), ближний бой ударом левой руки, настройки в `BinariesVR\tfocvr.ini` и установщик.

Ещё не перенесено из TWFC-VR: жест броска гранаты, хват грипами и меню настроек VR в шлеме.

![Управление](_vrmod/docs/controls_ru.png)

## Структура

| Путь | Что там |
|---|---|
| `_vrmod\src\` | исходники мода (C++, MSVC x86) |
| `_vrmod\build.bat` | сборка DLL и копирование в `BinariesVR\` |
| `_vrmod\installer\` | установщик (`build_installer.bat` → `_vrmod\dist\TFOC-VR-Setup.exe`), запуск и инструкции |
| `_vrmod\tools\` | скрипты для исследований (только чтение памяти процесса) и перенос окна за экран |
| `_vrmod\HANDOFF.md` | находки и заметки для продолжения |
| `BinariesVR\dgVoodoo.conf` | настройки dgVoodoo, на которые рассчитан мод |

## Благодарности

dgVoodoo 2 — Dege. Transformers: Fall of Cybertron © Hasbro / Activision; файлов игры в репозитории нет.
