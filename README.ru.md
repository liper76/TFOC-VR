# TFOC-VR

VR-мод для **Transformers: Fall of Cybertron** (Steam, 2012) в разработке. Это перенос мода
[TWFC-VR](https://github.com/liper76/TWFC-VR) для War for Cybertron.

[English version](README.md)

## Состояние

Ранние исследования. Игру можно показать на плоском виртуальном экране в шлеме (OpenXR, проверено только на тестовом рантайме); стерео-3D, отслеживания головы и VR-управления пока нет.

Что уже есть:
- `BinariesVR\` — отдельная копия exe игры с dgVoodoo (D3D9 → D3D11), оригинальная `Binaries\` не трогается;
- `_vrmod\src\` — минимальный прокси `xinput1_3.dll`: пишет `BinariesVR\tfocvr.log`, находит таблицы имён и объектов движка и сохраняет их дамп.

## Структура

| Путь | Что там |
|---|---|
| `_vrmod\src\` | исходники мода (C++, MSVC x86) |
| `_vrmod\build.bat` | сборка DLL и копирование в `BinariesVR\` |
| `_vrmod\tools\` | скрипты для исследований (только чтение памяти процесса) и перенос окна за экран |
| `_vrmod\HANDOFF.md` | находки и заметки для продолжения |
| `BinariesVR\dgVoodoo.conf` | настройки dgVoodoo, на которые рассчитан мод |

## Благодарности

dgVoodoo 2 — Dege. Transformers: Fall of Cybertron © Hasbro / Activision; файлов игры в репозитории нет.
