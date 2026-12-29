# Q2PRO-X 1.6.2 HF2 — исходники

Здесь собраны исходники клиента **Q2PRO-X 1.6.2 HF2 by ly** для Windows x64. Состав этой копии для разработчиков описан в [docs/EXPORT.md](docs/EXPORT.md).

В HF2 настройка **Fullbright colors** в режиме «Модель+части» распространяется и на оружие в руках других игроков. Теперь при выборе белого цвета оружие становится белым. Если отключить эту настройку, останется видна текстура. В меню OpenTDM-X списки ротации карт и стилей для отдельных карт открываются одним щелчком. Кнопка «Назад» возвращает на предыдущую страницу без зацикливания.

В HF1 исправлены цвета тел, остающихся после возрождения игрока. В режимах «Модель» и «Модель+части» клиент выбирает цвета по отображаемой модели, даже когда сервер назначает телу новый номер. Это проверяет [отдельный тест](tools/test_player_body_colors.c).

## Как собрать

Нужно (подробно — [docs/BUILD.md](docs/BUILD.md)):

* MinGW-w64 GCC 14.1 с 32-битной частью (`-m32`), модель потоков win32, в `PATH`;
* Python 3.12+ и `pip install meson==1.10.2 ninja==1.12.1`;
* подключение к интернету для первой загрузки зависимостей. Вход в GitHub не требуется.

```powershell
git clone https://github.com/Quake-Journey/Q2PRO-X-Source.git
cd Q2PRO-X-Source
python tools\fetch_dependencies.py
powershell -ExecutionPolicy Bypass -File tools\build_windows.ps1 -SkipFetch
```

Готовый клиент — папка `dist\`. Данных оригинального Quake II в ней нет:
положи `pak*.pak` из своего Quake II в `dist\baseq2\` или скопируй `dist\`
в папку Quake II и запусти `Q2PRO-X.exe`.

Проверки исходников: `python tools\run_checks.py`.
Сторонние компоненты и лицензии — [docs/THIRD_PARTY.md](docs/THIRD_PARTY.md).
