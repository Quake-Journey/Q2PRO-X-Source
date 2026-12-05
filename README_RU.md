# Q2PRO-X 1.6.1 HF1 — исходники

Исходный код клиента Q2PRO-X для Windows x64, версия **1.6.1 HF1 by ly**.
Это проверенная копия для разработки, сделанная из принятого HF5, со своей
историей. Что вошло, что нет и как она обновляется — в
[docs/EXPORT.md](docs/EXPORT.md).

## Как собрать

Нужно (подробно — [docs/BUILD.md](docs/BUILD.md)):

* MinGW-w64 GCC 14.1 с 32-битной частью (`-m32`), модель потоков win32, в `PATH`;
* Python 3.12+ и `pip install meson==1.10.2 ninja==1.12.1`;
* доступ на чтение к этому репозиторию (вход через `gh auth login`,
  Git Credential Manager или переменную `GH_TOKEN`) — один раз, чтобы скачать
  ресурсы из релиза.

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
