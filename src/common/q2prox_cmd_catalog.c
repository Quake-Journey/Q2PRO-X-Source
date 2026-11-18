/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.
*/

/*
 * Q2PRO-X 1.5 — native console-command catalog (see inc/common/q2prox_cmd_catalog.h).
 *
 * Every row below was resolved against a real registration in this tree by
 * tools/audit_console_command_registrations.py, and
 * tools/check_q2prox_cmd_catalog_contract.py re-proves that on every run:
 * a row naming a command nothing registers is a build-time failure, not a
 * card that quietly does nothing when the user presses Enter.
 *
 * Excluded registration classes and why — the audit found 632 registered
 * names in this build and only the ones a player actually types belong here:
 *
 *   +x / -x bind halves (44)   plumbing for `bind`, meaningless typed;
 *   *_fixture, *test, crash,   in-binary test/diagnostic entry points;
 *   doublefree, printjunk,
 *   error, errordrop, freeze,
 *   recycle, extract, dns
 *   _echo, _ui_*              underscore-prefixed engine/menu internals;
 *   ui_*                      .menu-script callbacks, not console commands;
 *   src/server/ commands      dedicated-server side, not client-facing;
 *   game-DLL forwards         registered by the mod, come and go with it;
 *   the 146 slash rows        already owned by the quick-command provider
 *                             (`/видео`, `/avfx*`, browsers, HUD editors);
 *   Q2PRO-X feature commands  reachable through their own menus/overlays and
 *                             already described there (cl_avfx_*, network_god_*,
 *                             demo_browser_*, game_stats_*, music_online_*, ...);
 *   sets                      writes SERVERINFO, which a client cannot use —
 *                             including it as a client recommendation would be
 *                             misleading, so it is deliberately absent.
 */

#include "shared/shared.h"
#include "common/cmd.h"
#include "common/q2prox_cmd_catalog.h"

#define G_CFG   Q2PX_CMDCAT_GROUP_CONFIG
#define G_KEY   Q2PX_CMDCAT_GROUP_KEYS_CONSOLE
#define G_FIL   Q2PX_CMDCAT_GROUP_FILES
#define G_DEM   Q2PX_CMDCAT_GROUP_DEMOS_CAPTURE
#define G_CON   Q2PX_CMDCAT_GROUP_CONNECTION
#define G_AV    Q2PX_CMDCAT_GROUP_AV
#define G_CHT   Q2PX_CMDCAT_GROUP_CHAT
#define G_APP   Q2PX_CMDCAT_GROUP_APPLICATION
#define G_VIS   Q2PX_CMDCAT_GROUP_VISUALS
#define G_HUD   Q2PX_CMDCAT_GROUP_GAME_HUD
#define G_MUS   Q2PX_CMDCAT_GROUP_MUSIC_VOICE
#define G_NWT   Q2PX_CMDCAT_GROUP_NETWORK_TOOLS
#define G_UI    Q2PX_CMDCAT_GROUP_MENUS
#define G_SRV   Q2PX_CMDCAT_GROUP_LOCAL_SERVER
#define G_BOT   Q2PX_CMDCAT_GROUP_BOTS

#define R_INFO  Q2PX_CMDCAT_RISK_INFO
#define R_SESS  Q2PX_CMDCAT_RISK_SESSION
#define R_FILE  Q2PX_CMDCAT_RISK_WRITES_FILE
#define R_DEST  Q2PX_CMDCAT_RISK_DESTRUCTIVE
#define R_NET   Q2PX_CMDCAT_RISK_NETWORK

#define PREFILL Q2PX_CMDCAT_ACTION_PREFILL_CONSOLE

static const q2px_cmdcat_entry_t cmdcat[] = {
{ "cl_appearance_preset_factory", "cl_appearance_preset_factory", G_UI, R_SESS, PREFILL,
  "Apply an appearance preset", "Применить пресет оформления",
  "Changes menu, logo, version, music visualization and console control colours. Default restores the original appearance. Gameplay and AVFX are not part of these presets.",
  "Меняет оформление меню, логотипа, версии, визуализации музыки и кнопок консоли. default возвращает заводской вид. Игровые настройки и AVFX в эти пресеты не входят.",
  "cl_appearance_preset_factory <name>", "cl_appearance_preset_factory fire", "", "", "" },


/* ===================== Configuration, scripts, cvars ===================== */

{ "writeconfig", "writeconfig", G_CFG, R_FILE, PREFILL,
  "Export configuration to a CFG file",
  "Экспорт конфигурации в CFG-файл",
  "Writes the current configuration into configs/<filename>.cfg. With no "
  "content flags what it saves depends on cl_writeconfig_full: 0 (the "
  "default) saves key bindings and archived cvars, as it always has; 1 "
  "saves the same thing as an explicit -b -m -a, meaning every binding, "
  "every alias of yours and every cvar whose value differs from its "
  "default. Explicit flags always win: if you write -a, -b, -c or -m "
  "yourself you get exactly that, and the setting is ignored. This is a "
  "manual, legacy-style CFG export — it is NOT the same thing as Q2PRO-X "
  "global/local preset persistence, which has its own storage.",
  "Записывает текущую конфигурацию в configs/<имя>.cfg. Без флагов "
  "содержимого объём зависит от cl_writeconfig_full: 0 (по умолчанию) — "
  "сохраняются "
  "привязки клавиш и архивируемые переменные, как было всегда; 1 — "
  "сохраняется то же "
  "самое, что явное -b -m -a, то есть все привязки, все ваши алиасы и "
  "каждая переменная, значение которой отличается от значения по "
  "умолчанию. Явные флаги всегда главнее: если вы сами написали -a, -b, "
  "-c или -m, записывается ровно это, а настройка игнорируется. Это "
  "ручной экспорт в старом стиле CFG — он НЕ заменяет глобальные/локальные "
  "пресеты Q2PRO-X, у которых своё хранилище.",
  "writeconfig [-a|--aliases] [-b|--bindings] [-c|--cvars] [-m|--modified] <filename>",
  "writeconfig -b -m -a myconfig",
  "",
  "-a / --aliases   include command aliases\n"
  "-b / --bindings  include key bindings\n"
  "-c / --cvars     include archived cvars\n"
  "-m / --modified  include modified cvars\n"
  "-h / --help      print command help",
  "-a / --aliases   включить алиасы команд\n"
  "-b / --bindings  включить привязки клавиш\n"
  "-c / --cvars     включить архивируемые переменные\n"
  "-m / --modified  включить изменённые переменные\n"
  "-h / --help      показать справку по команде" },

{ "exec", "exec", G_CFG, R_SESS, PREFILL,
  "Run a config script",
  "Выполнить конфиг-скрипт",
  "Reads a .cfg file and executes every line in it as a console command.",
  "Читает .cfg-файл и выполняет каждую его строку как консольную команду.",
  "exec <filename>", "exec myconfig.cfg", "", "", "" },

{ "alias", "alias", G_CFG, R_SESS, PREFILL,
  "Create or list command aliases",
  "Создать алиас команды или показать список",
  "With no arguments prints every user alias. With a name and a command line, "
  "binds that name to the command line so it can be used as a command.",
  "Без аргументов печатает все пользовательские алиасы. С именем и строкой "
  "команды привязывает это имя к строке, после чего его можно вызывать как "
  "команду.",
  "alias [name [command]]", "alias qsave \"writeconfig quick\"", "", "", "" },

{ "unalias", "unalias", G_CFG, R_SESS, PREFILL,
  "Delete a command alias",
  "Удалить алиас команды",
  "Removes a previously created alias.",
  "Удаляет ранее созданный алиас.",
  "unalias <name>", "unalias qsave", "", "", "" },

{ "cmdlist", "cmdlist", G_CFG, R_INFO, PREFILL,
  "List registered console commands",
  "Список зарегистрированных консольных команд",
  "Prints every command currently registered in the engine, optionally "
  "filtered by a wildcard pattern.",
  "Печатает все команды, зарегистрированные в движке в данный момент; можно "
  "отфильтровать по шаблону с подстановкой.",
  "cmdlist [wildcard]", "cmdlist screenshot*", "", "", "" },

{ "macrolist", "macrolist", G_CFG, R_INFO, PREFILL,
  "List console macros",
  "Список консольных макросов",
  "Prints the $macro names the console can expand inside a command line, "
  "such as $health or $mapname.",
  "Печатает имена $макросов, которые консоль подставляет внутри командной "
  "строки, например $health или $mapname.",
  "macrolist [wildcard]", "macrolist", "", "", "" },

{ "echo", "echo", G_CFG, R_INFO, PREFILL,
  "Print text to the console",
  "Вывести текст в консоль",
  "Prints its arguments back to the console. Mostly useful inside aliases and "
  "config scripts to report what they are doing.",
  "Печатает свои аргументы обратно в консоль. Полезно в основном внутри "
  "алиасов и конфиг-скриптов, чтобы показать, что они делают.",
  "echo <text>", "echo config loaded", "", "", "" },

{ "wait", "wait", G_CFG, R_SESS, PREFILL,
  "Pause command execution for frames",
  "Задержать выполнение команд на кадры",
  "Delays the rest of the command buffer by the given number of client "
  "frames (1 if omitted). Used inside aliases to sequence commands that must "
  "not run in the same frame.",
  "Задерживает остаток буфера команд на указанное число клиентских кадров "
  "(1, если число не указано). Применяется в алиасах, когда команды нельзя "
  "выполнять в одном кадре.",
  "wait [frames]", "wait 10", "", "", "" },

{ "set", "set", G_CFG, R_SESS, PREFILL,
  "Set a console variable",
  "Задать значение переменной",
  "Assigns a value to a console variable, creating it if it does not exist. "
  "The optional trailing flag marks the new variable as userinfo (u) or "
  "serverinfo (s).",
  "Присваивает значение консольной переменной, создавая её при отсутствии. "
  "Необязательный флаг в конце помечает новую переменную как userinfo (u) "
  "или serverinfo (s).",
  "set <variable> <value> [u|s]", "set cl_pitchspeed 200", "", "", "" },

{ "seta", "seta", G_CFG, R_SESS, PREFILL,
  "Set a variable and mark it archived",
  "Задать переменную и пометить её архивируемой",
  "Like `set`, but also marks the variable as archived so it is saved into "
  "written configuration files.",
  "Как `set`, но дополнительно помечает переменную архивируемой, чтобы она "
  "попадала в записываемые конфигурационные файлы.",
  "seta <variable> <value>", "seta name Player", "", "", "" },

{ "setu", "setu", G_CFG, R_SESS, PREFILL,
  "Set a userinfo variable",
  "Задать userinfo-переменную",
  "Sets a variable and marks it USERINFO: its value is part of the player "
  "info string sent to the server, so servers and other players can see it. "
  "Use it for things a server must know about you (name, skin, rate) — not "
  "for ordinary local settings.",
  "Задаёт переменную и помечает её USERINFO: её значение входит в строку "
  "информации об игроке, которая отправляется на сервер, поэтому её видят "
  "сервер и другие игроки. Подходит для того, что сервер должен знать о вас "
  "(имя, скин, rate), и не подходит для обычных локальных настроек.",
  "setu <variable> <value>", "setu skin male/grunt", "", "", "" },

{ "cvarlist", "cvarlist", G_CFG, R_INFO, PREFILL,
  "List console variables",
  "Список консольных переменных",
  "Prints console variables, optionally filtered by flags. The Cvar Browser "
  "is the searchable version of this with descriptions.",
  "Печатает консольные переменные, при желании отфильтрованные по флагам. "
  "Браузер переменных — это его версия с поиском и описаниями.",
  "cvarlist [-acfhlmnrstuv] [wildcard]", "cvarlist -m",
  "",
  "-a archived   -c cheat-protected   -l latched\n"
  "-m modified   -n from command line -r read-only\n"
  "-s serverinfo -t user-created      -u userinfo\n"
  "-v show flags of each cvar         -h help",
  "-a архивируемые   -c защищённые читом   -l отложенные\n"
  "-m изменённые     -n из командной строки -r только чтение\n"
  "-s serverinfo     -t созданные пользователем -u userinfo\n"
  "-v показывать флаги каждой переменной   -h справка" },

{ "toggle", "toggle", G_CFG, R_SESS, PREFILL,
  "Toggle a variable between values",
  "Переключить переменную между значениями",
  "Flips a variable between 0 and 1, or cycles it through an explicit list of "
  "values given after the name. Made for binds.",
  "Переключает переменную между 0 и 1 либо перебирает явный список значений, "
  "указанный после имени. Сделано для привязок клавиш.",
  "toggle <variable> [values]", "toggle cl_avfx_rain", "", "", "" },

{ "inc", "inc", G_CFG, R_SESS, PREFILL,
  "Increase a numeric variable",
  "Увеличить числовую переменную",
  "Adds the given amount to a numeric variable (1 if omitted).",
  "Прибавляет к числовой переменной указанную величину (1, если не указана).",
  "inc <variable> [value]", "inc fov 5", "", "", "" },

{ "dec", "dec", G_CFG, R_SESS, PREFILL,
  "Decrease a numeric variable",
  "Уменьшить числовую переменную",
  "Subtracts the given amount from a numeric variable (1 if omitted).",
  "Вычитает из числовой переменной указанную величину (1, если не указана).",
  "dec <variable> [value]", "dec fov 5", "", "", "" },

{ "reset", "reset", G_CFG, R_DEST, PREFILL,
  "Reset one variable to its default",
  "Сбросить одну переменную к значению по умолчанию",
  "Restores a single console variable to its built-in default value.",
  "Возвращает одну консольную переменную к её встроенному значению по умолчанию.",
  "reset <variable>", "reset fov", "", "", "" },

{ "resetall", "resetall", G_CFG, R_DEST, PREFILL,
  "Reset every variable to defaults",
  "Сбросить все переменные к значениям по умолчанию",
  "Restores ALL console variables to their built-in defaults at once. Your "
  "current settings are lost unless they were saved to a file first.",
  "Возвращает ВСЕ консольные переменные к встроенным значениям по умолчанию "
  "сразу. Текущие настройки будут потеряны, если их предварительно не "
  "сохранить в файл.",
  "resetall", "resetall", "", "", "" },

/* ========================== Keys and the console ========================= */

{ "bind", "bind", G_KEY, R_SESS, PREFILL,
  "Bind a command to a key",
  "Привязать команду к клавише",
  "With a key only, prints what that key currently does. With a key and a "
  "command, makes the key run that command.",
  "С одной только клавишей печатает, что она сейчас делает. С клавишей и "
  "командой заставляет клавишу выполнять эту команду.",
  "bind <key> [command]", "bind F5 \"screenshot\"", "", "", "" },

{ "unbind", "unbind", G_KEY, R_DEST, PREFILL,
  "Remove one key binding",
  "Удалить одну привязку клавиши",
  "Clears the command bound to a single key.",
  "Очищает команду, привязанную к одной клавише.",
  "unbind <key>", "unbind F5", "", "", "" },

{ "unbindall", "unbindall", G_KEY, R_DEST, PREFILL,
  "Remove every key binding",
  "Удалить все привязки клавиш",
  "Clears every key binding at once, including movement and weapon keys. The "
  "game becomes unplayable until keys are bound again or a config is loaded.",
  "Очищает все привязки клавиш сразу, включая движение и оружие. До повторной "
  "привязки или загрузки конфига играть будет невозможно.",
  "unbindall", "unbindall", "", "", "" },

{ "bindlist", "bindlist", G_KEY, R_INFO, PREFILL,
  "List current key bindings",
  "Показать текущие привязки клавиш",
  "Prints every key that currently has a command bound to it.",
  "Печатает все клавиши, к которым сейчас привязана команда.",
  "bindlist", "bindlist", "", "", "" },

{ "toggleconsole", "toggleconsole", G_KEY, R_SESS, PREFILL,
  "Open or close the console",
  "Открыть или закрыть консоль",
  "Shows the console if it is hidden and hides it if it is shown. This is "
  "what the tilde key is bound to by default.",
  "Показывает консоль, если она скрыта, и скрывает, если показана. Именно эта "
  "команда по умолчанию привязана к клавише тильды.",
  "toggleconsole", "toggleconsole", "", "", "" },

{ "clear", "clear", G_KEY, R_DEST, PREFILL,
  "Clear the console scrollback",
  "Очистить историю консоли",
  "Erases the console text buffer. Nothing on disk is touched.",
  "Стирает текстовый буфер консоли. Ничего на диске не затрагивается.",
  "clear", "clear", "", "", "" },

{ "clearnotify", "clearnotify", G_KEY, R_SESS, PREFILL,
  "Clear the on-screen notify lines",
  "Убрать всплывающие строки с экрана",
  "Immediately removes the console lines that are drawn over the game view.",
  "Немедленно убирает строки консоли, которые рисуются поверх игрового экрана.",
  "clearnotify", "clearnotify", "", "", "" },

{ "condump", "condump", G_KEY, R_FILE, PREFILL,
  "Save the console text to a file",
  "Сохранить текст консоли в файл",
  "Writes the current console scrollback into a text file so it can be read "
  "or attached to a bug report.",
  "Записывает текущую историю консоли в текстовый файл, чтобы её можно было "
  "прочитать или приложить к отчёту об ошибке.",
  "condump <filename>", "condump session", "", "", "" },

/* ========================= Files and discovery ========================== */

{ "path", "path", G_FIL, R_INFO, PREFILL,
  "Show the file search path",
  "Показать путь поиска файлов",
  "Prints the current search path: which directories and PAK/PKZ files the "
  "engine reads game data from, in priority order.",
  "Печатает текущий путь поиска: из каких каталогов и PAK/PKZ-файлов движок "
  "читает игровые данные, в порядке приоритета.",
  "path", "path", "", "", "" },

{ "dir", "dir", G_FIL, R_INFO, PREFILL,
  "List files in a game directory",
  "Показать файлы в игровом каталоге",
  "Lists the contents of a virtual game directory, optionally limited to one "
  "extension.",
  "Показывает содержимое виртуального игрового каталога, при желании только "
  "для одного расширения.",
  "dir <directory> [.extension]", "dir demos .dm2", "", "", "" },

{ "fdir", "fdir", G_FIL, R_INFO, PREFILL,
  "Find game files by pattern",
  "Найти игровые файлы по шаблону",
  "Searches the whole search path for files matching a wildcard filter.",
  "Ищет по всему пути поиска файлы, подходящие под шаблон с подстановкой.",
  "fdir <filter>", "fdir *.pcx", "", "", "" },

{ "whereis", "whereis", G_FIL, R_INFO, PREFILL,
  "Show which pack a file comes from",
  "Показать, откуда берётся файл",
  "Reports which directory or PAK file actually provides a given game path — "
  "the answer to \"why am I getting the wrong texture\".",
  "Сообщает, какой каталог или PAK-файл на самом деле отдаёт указанный "
  "игровой путь — ответ на вопрос «почему берётся не та текстура».",
  "whereis <path> [all]", "whereis textures/e1u1/floor.wal", "", "", "" },

{ "link", "link", G_FIL, R_SESS, PREFILL,
  "Redirect a virtual path (read-only)",
  "Перенаправить виртуальный путь (только чтение)",
  "Creates a path link so requests for one virtual game path are served from "
  "another. Affects READING only and lasts for this session; it does not move "
  "or modify anything on disk. With no arguments it lists existing links.",
  "Создаёт связь путей, чтобы запросы одного виртуального игрового пути "
  "обслуживались из другого. Влияет только на ЧТЕНИЕ и действует в текущем "
  "сеансе; на диске ничего не перемещается и не изменяется. Без аргументов "
  "печатает существующие связи.",
  "link [name target]", "link", "", "", "" },

{ "unlink", "unlink", G_FIL, R_SESS, PREFILL,
  "Remove a virtual path link",
  "Удалить связь виртуальных путей",
  "Removes a link created by `link`. Nothing on disk is deleted — despite the "
  "name, this is not a file deletion command.",
  "Удаляет связь, созданную командой `link`. На диске ничего не удаляется — "
  "вопреки названию, это не команда удаления файлов.",
  "unlink <name>", "unlink", "", "", "" },

{ "softlink", "softlink", G_FIL, R_SESS, PREFILL,
  "Create a symbolic path link (read-only)",
  "Создать символическую связь путей (только чтение)",
  "Creates a symbolic link between virtual quake paths, effective for reading "
  "only. With no arguments it lists existing symbolic links.",
  "Создаёт символическую связь между виртуальными quake-путями, действующую "
  "только на чтение. Без аргументов печатает существующие связи.",
  "softlink [name target]", "softlink", "", "", "" },

{ "softunlink", "softunlink", G_FIL, R_SESS, PREFILL,
  "Remove a symbolic path link",
  "Удалить символическую связь путей",
  "Removes a link created by `softlink`. No file on disk is deleted.",
  "Удаляет связь, созданную командой `softlink`. Файлы на диске не удаляются.",
  "softunlink <name>", "softunlink", "", "", "" },

{ "fs_restart", "fs_restart", G_FIL, R_DEST, PREFILL,
  "Restart the file system",
  "Перезапустить файловую систему",
  "Tears down and rebuilds the whole file system: the search path is rescanned "
  "and every cached game file handle is dropped. Heavy, and normally only "
  "needed after changing game directories or adding PAK files while running.",
  "Полностью пересоздаёт файловую систему: путь поиска пересканируется, все "
  "закэшированные дескрипторы игровых файлов сбрасываются. Операция тяжёлая и "
  "обычно нужна только после смены игровых каталогов или добавления "
  "PAK-файлов во время работы.",
  "fs_restart", "fs_restart", "", "", "" },

{ "fs_stats", "fs_stats", G_FIL, R_INFO, PREFILL,
  "Show file-system statistics",
  "Показать статистику файловой системы",
  "Prints file-system cache and lookup statistics.",
  "Печатает статистику кэша и поиска файловой системы.",
  "fs_stats", "fs_stats", "", "", "" },

/* ========================== Demos and capture =========================== */

{ "demo", "demo", G_DEM, R_SESS, PREFILL,
  "Play back a demo file",
  "Воспроизвести демо-запись",
  "Searches the current mod, baseq2, then other local mod folders. "
  "Use mod/filename or --mod to choose one mod; duplicate matches are reported. "
  "Absolute disk paths also work without copying; Far-style quotes around only the filename are supported.",
  "Ищет демо в текущем моде, baseq2, затем в остальных локальных модах. "
  "Путь мод/имя или --mod выбирает один мод; о совпадениях сообщается в консоли. "
  "Абсолютный путь открывает внешнюю демку без копирования. Поддерживаются кавычки Far только вокруг имени файла.",
  "demo [--mod <mod>] <filename-or-absolute-path> [compat]", "demo \"O:/Demos/match.mvd2\"", "",
  "-g / --mod <mod>  search only this mod\n-h / --help  command help",
  "-g / --mod <мод>  искать только в этом моде\n-h / --help  справка" },

{ "record", "record", G_DEM, R_FILE, PREFILL,
  "Start recording a demo",
  "Начать запись демо",
  "Records the current game into demos/<filename>.dm2 until `stop`.",
  "Записывает текущую игру в demos/<имя>.dm2 до команды `stop`.",
  "record [-zes] <filename>", "record -z mydemo",
  "",
  "-z / --compress  compress the demo with gzip\n"
  "-e / --extended  use extended packet size\n"
  "-s / --standard  use standard packet size\n"
  "-h / --help      print command help",
  "-z / --compress  сжать демо gzip'ом\n"
  "-e / --extended  расширенный размер пакета\n"
  "-s / --standard  стандартный размер пакета\n"
  "-h / --help      показать справку по команде" },

{ "stop", "stop", G_DEM, R_SESS, PREFILL,
  "Stop recording",
  "Остановить запись",
  "Finishes the demo being recorded and closes its file.",
  "Завершает записываемое демо и закрывает его файл.",
  "stop", "stop", "", "", "" },

{ "suspend", "suspend", G_DEM, R_SESS, PREFILL,
  "Pause demo recording",
  "Приостановить запись демо",
  "Temporarily stops writing frames into the demo without closing it.",
  "Временно прекращает запись кадров в демо, не закрывая его.",
  "suspend", "suspend", "", "", "" },

{ "resume", "resume", G_DEM, R_SESS, PREFILL,
  "Resume demo recording",
  "Продолжить запись демо",
  "Continues writing frames into a demo that was suspended.",
  "Возобновляет запись кадров в приостановленное демо.",
  "resume", "resume", "", "", "" },

{ "seek", "seek", G_DEM, R_SESS, PREFILL,
  "Jump to a position in a demo",
  "Перейти к позиции в демо",
  "Moves demo playback to an absolute time or percentage, or by a relative "
  "offset when the value starts with + or -.",
  "Перемещает воспроизведение демо к абсолютному времени или проценту, либо на "
  "относительное смещение, если значение начинается с + или -.",
  "seek [+-]<timespec|percent>[%]", "seek +30", "", "", "" },

{ "screencoor", "screencoor", G_DEM, R_FILE, PREFILL,
  "Screenshot with camera coordinates",
  "Скриншот с координатами камеры",
  "Saves a numbered screenshot with the captured camera position and yaw (viewpos), e.g. quake001_(479 -234 -338) -90.jpg. Requires a map or demo. Format and quality follow screenshot settings. Existing images are not overwritten.",
  "Сохраняет нумерованный скриншот с координатами и углом камеры (viewpos) снятого кадра, например quake001_(479 -234 -338) -90.jpg. Нужна карта или демка. Формат и качество берутся из настроек скриншотов. Существующие снимки не перезаписываются.",
  "screencoor [jpg|png|tga]", "screencoor", "screenshot, viewpos", "", "" },

{ "screenshot", "screenshot", G_DEM, R_FILE, PREFILL,
  "Take a screenshot",
  "Сделать снимок экрана",
  "Saves a screenshot into screenshots/, numbering the file automatically. "
  "The format follows the optional argument, otherwise the screenshot format "
  "cvar. Format-specific variants exist as separate commands.",
  "Сохраняет снимок экрана в screenshots/, автоматически нумеруя файл. Формат "
  "берётся из необязательного аргумента, иначе из переменной формата снимков. "
  "Для конкретных форматов есть отдельные команды.",
  "screenshot [format]", "screenshot png",
  "screenshottga, screenshotjpg, screenshotpng, screenshotjxr", "", "" },

{ "screenshottga", "screenshottga", G_DEM, R_FILE, PREFILL,
  "Take a TGA screenshot",
  "Снимок экрана в TGA",
  "Saves an uncompressed TGA screenshot. Largest files, no quality loss.",
  "Сохраняет несжатый снимок в TGA. Самые большие файлы, без потери качества.",
  "screenshottga [name]", "screenshottga shot", "screenshot", "", "" },

{ "screenshotjpg", "screenshotjpg", G_DEM, R_FILE, PREFILL,
  "Take a JPEG screenshot",
  "Снимок экрана в JPEG",
  "Saves a JPEG screenshot. The optional second argument is the quality.",
  "Сохраняет снимок в JPEG. Необязательный второй аргумент — качество.",
  "screenshotjpg [name] [quality]", "screenshotjpg shot 95", "screenshot", "", "" },

{ "screenshotpng", "screenshotpng", G_DEM, R_FILE, PREFILL,
  "Take a PNG screenshot",
  "Снимок экрана в PNG",
  "Saves a lossless PNG screenshot. The optional second argument is the "
  "compression level.",
  "Сохраняет снимок без потерь в PNG. Необязательный второй аргумент — уровень "
  "сжатия.",
  "screenshotpng [name] [compression]", "screenshotpng shot", "screenshot", "", "" },

{ "screenshotjxr", "screenshotjxr", G_DEM, R_FILE, PREFILL,
  "Take an HDR (JPEG XR) screenshot",
  "HDR-снимок экрана (JPEG XR)",
  "Saves a high-dynamic-range screenshot in JPEG XR, which keeps HDR "
  "brightness that ordinary formats clip away.",
  "Сохраняет снимок с расширенным динамическим диапазоном в JPEG XR, "
  "сохраняя HDR-яркость, которую обычные форматы обрезают.",
  "screenshotjxr [name]", "screenshotjxr shot", "screenshot", "", "" },

{ "screenshothdr", "screenshothdr", G_DEM, R_FILE, PREFILL,
  "Save an HDR screenshot",
  "Сохранить HDR-снимок",
  "Saves the finished HDR frame in the selected format. With no argument, uses gl_hdr_screenshot_format. Use all to save the same frame in all six variants for comparison.",
  "Сохраняет готовый HDR-кадр в выбранном формате. Без аргумента берёт формат из gl_hdr_screenshot_format. С аргументом all сохраняет один кадр во всех шести вариантах для сравнения.",
  "screenshothdr [jxr|jxl-lossless|jxl|avif10|avif12|uhdr|all] [name]",
  "screenshothdr all hdr-test", "screenshotjxr, screenshotjxl, gl_hdr_screenshot_format", "", "" },

{ "screenshotjxl", "screenshotjxl", G_DEM, R_FILE, PREFILL,
  "Save an HDR JPEG XL screenshot",
  "Сохранить HDR-снимок в JPEG XL",
  "Saves a compact, high-quality HDR JPEG XL screenshot. For lossless JPEG XL use screenshothdr jxl-lossless.",
  "Сохраняет компактный HDR-снимок в JPEG XL с высоким качеством. Для записи без потерь используй screenshothdr jxl-lossless.",
  "screenshotjxl [name]", "screenshotjxl shot", "screenshothdr, screenshotjxr", "", "" },

/* ======================= Connection and servers ========================= */

{ "connect", "connect", G_CON, R_NET, PREFILL,
  "Connect to a server",
  "Подключиться к серверу",
  "Connects to the given server. Hostname lookup runs in the background (up to 15 seconds), keeping the interface and audio responsive. disconnect cancels a pending lookup; a new connect replaces it. Console shortcut: paste an IP address or hostname and press Tab to prepare connect; an omitted port becomes 27910. Press Enter to connect.",
  "Подключается к указанному серверу. Поиск IP по имени выполняется в фоне (до 15 секунд), не блокируя интерфейс и звук. disconnect отменяет поиск, новый connect заменяет его. В консоли можно вставить IP-адрес либо имя сервера и нажать Tab: подставится connect с адресом и портом 27910, если порт не указан. Для подключения нажми Enter.",
  "connect <server>", "connect 127.0.0.1:27910", "", "", "" },

{ "disconnect", "disconnect", G_CON, R_SESS, PREFILL,
  "Leave the current game",
  "Выйти из текущей игры",
  "Cancels a pending server address lookup or drops the connection and returns to the menu.",
  "Отменяет незавершённый поиск адреса сервера либо разрывает соединение и возвращает в меню.",
  "disconnect", "disconnect", "", "", "" },

{ "reconnect", "reconnect", G_CON, R_NET, PREFILL,
  "Reconnect to the last server",
  "Переподключиться к последнему серверу",
  "Connects again to the current process server, or after a new launch to the newest successfully played remote server retained in global history.",
  "Снова подключается к серверу текущего процесса, а после нового запуска — к последнему успешно сыгранному удаленному серверу из глобальной истории.",
  "reconnect", "reconnect", "", "", "" },

{ "reconnect_history", "reconnect_history", G_CON, R_INFO, PREFILL,
  "Show recent server history",
  "Показать историю последних серверов",
  "Prints the global history authority, limit, last play context and retained servers with mod and UTC time.",
  "Показывает глобальное хранилище, лимит, последний игровой контекст и сохраненные серверы с модом и временем UTC.",
  "reconnect_history", "reconnect_history", "", "", "" },

{ "reconnect_history_clear", "reconnect_history_clear", G_CON, R_SESS, PREFILL,
  "Clear recent server history",
  "Очистить историю последних серверов",
  "Clears the global recent-server history without changing its configured limit. Server-originated use is refused.",
  "Очищает глобальную историю последних серверов, не меняя заданный лимит. Вызов со стороны сервера запрещен.",
  "reconnect_history_clear", "reconnect_history_clear", "", "", "" },

{ "pingservers", "pingservers", G_CON, R_NET, PREFILL,
  "Ping servers on the network",
  "Опросить серверы в сети",
  "Broadcasts status requests to find and measure servers. The Q2PRO-X server "
  "browser does this with a list and filters.",
  "Рассылает запросы состояния, чтобы найти серверы и измерить пинг. Браузер "
  "серверов Q2PRO-X делает то же самое со списком и фильтрами.",
  "pingservers", "pingservers", "", "", "" },

{ "serverstatus", "serverstatus", G_CON, R_NET, PREFILL,
  "Query one server's status",
  "Запросить состояние сервера",
  "Asks a server for its settings and player list. With no address, asks the "
  "server you are connected to.",
  "Запрашивает у сервера его настройки и список игроков. Без адреса "
  "спрашивает сервер, к которому вы подключены.",
  "serverstatus [address]", "serverstatus", "", "", "" },

{ "protocol_info", "protocol_info", G_CON, R_INFO, PREFILL,
  "Show the network protocol and the server update rate",
  "Показать сетевой протокол и частоту обновлений сервера",
  "Prints the cl_protocol preference and the protocol actually negotiated, then "
  "the update-rate state: timing source (connection, local server, DM2 or MVD "
  "demo), cl_serverfps_adapt and cl_updaterate, what was sent and answered, the "
  "snapshot rate and its clock (legacy or exact), the server's own sv_fps with "
  "its source when available. Frame clock offset is a clock origin, not loss; rate/clock transitions count both frequency and timing-mode changes. Also shows saved/effective packet caps and nominal command cadence. Live GTV and demo playback are labelled separately. It does not modify the connection.",
  "Показывает настройку cl_protocol и фактически согласованный протокол, затем "
  "состояние частоты обновлений: источник времени (подключение, локальный "
  "сервер, демо DM2 или MVD), cl_serverfps_adapt и cl_updaterate, что отправлено "
  "и что сервер ответил, частоту кадров мира и её шкалу (обычная или точная), "
  "собственный sv_fps сервера с источником, если доступен. Смещение шкалы кадров — база часов, а не потери; смены частоты/шкалы учитывают частоту и режим часов. Также показаны сохранённый/рабочий лимиты пакетов и штатный темп команд. Прямой эфир GTV и демо отмечены отдельно. Команда не "
  "изменяет соединение.",
  "protocol_info", "protocol_info", "", "", "" },

{ "passive", "passive", G_CON, R_NET, PREFILL,
  "Wait for a passive connection",
  "Ожидать пассивное подключение",
  "Puts the client into passive mode, where it waits to be contacted by a "
  "server instead of connecting out. Used behind restrictive NAT.",
  "Переводит клиент в пассивный режим, в котором он ждёт обращения сервера "
  "вместо исходящего подключения. Применяется за жёстким NAT.",
  "passive", "passive", "", "", "" },

{ "rcon", "rcon", G_CON, R_NET, PREFILL,
  "Run a command on a remote server",
  "Выполнить команду на удалённом сервере",
  "Sends an administrative command to a server, authenticated by the rcon "
  "password cvar. It runs on the SERVER, not on your client, and only works "
  "if you are the server's administrator.",
  "Отправляет административную команду серверу, авторизуясь паролем rcon из "
  "переменной. Команда выполняется на СЕРВЕРЕ, а не на вашем клиенте, и "
  "работает только у администратора сервера.",
  "rcon <command>", "rcon status", "", "", "" },

/* ========================= Video, sound, assets ========================= */

{ "vid_restart", "vid_restart", G_AV, R_DEST, PREFILL,
  "Restart the video subsystem",
  "Перезапустить видеоподсистему",
  "Destroys and recreates the render context so latched video settings take "
  "effect. The screen goes black for a moment and every renderer resource is "
  "reloaded.",
  "Уничтожает и заново создаёт контекст рендера, чтобы применились отложенные "
  "настройки видео. Экран на мгновение чернеет, все ресурсы рендера "
  "перезагружаются.",
  "vid_restart", "vid_restart", "", "", "" },

{ "snd_restart", "snd_restart", G_AV, R_SESS, PREFILL,
  "Restart the sound subsystem",
  "Перезапустить звуковую подсистему",
  "Reinitialises audio so latched sound settings and a changed output device "
  "take effect. A game server cannot run it while \"Servers cannot control "
  "sound\" (s_server_control_lock) is on.",
  "Заново инициализирует звук, чтобы применились отложенные настройки и "
  "смена устройства вывода. Игровой сервер не может выполнить её, пока "
  "включён «Запрет серверу управлять звуком» (s_server_control_lock).",
  "snd_restart", "snd_restart", "", "", "" },

{ "play", "play", G_AV, R_INFO, PREFILL,
  "Play a sound file",
  "Проиграть звуковой файл",
  "Plays one or more sound files from the game data — handy for checking that "
  "a sound exists and how it sounds.",
  "Проигрывает один или несколько звуковых файлов из игровых данных — удобно, "
  "чтобы проверить наличие звука и как он звучит.",
  "play <sound> [...]", "play world/klaxon2.wav", "", "", "" },

{ "stopsound", "stopsound", G_AV, R_SESS, PREFILL,
  "Stop all playing sounds",
  "Остановить все звуки",
  "Silences every currently playing sound channel at once.",
  "Немедленно заглушает все воспроизводимые звуковые каналы.",
  "stopsound", "stopsound", "", "", "" },

{ "soundlist", "soundlist", G_AV, R_INFO, PREFILL,
  "List loaded sounds",
  "Список загруженных звуков",
  "Prints the sounds currently loaded into memory with their format details.",
  "Печатает загруженные в память звуки с их форматом.",
  "soundlist", "soundlist", "", "", "" },

{ "soundinfo", "soundinfo", G_AV, R_INFO, PREFILL,
  "Show audio output information",
  "Информация о звуковом выводе",
  "Prints the active sound backend, output rate, channel count and buffer "
  "layout.",
  "Печатает активный звуковой бэкенд, частоту вывода, число каналов и "
  "устройство буфера.",
  "soundinfo", "soundinfo", "", "", "" },

{ "imagelist", "imagelist", G_AV, R_INFO, PREFILL,
  "List loaded images and textures",
  "Список загруженных изображений и текстур",
  "Prints every image the renderer has loaded, with size and format. Useful "
  "for tracking texture memory.",
  "Печатает все изображения, загруженные рендером, с размером и форматом. "
  "Полезно для контроля памяти под текстуры.",
  "imagelist", "imagelist", "", "", "" },

{ "modellist", "modellist", G_AV, R_INFO, PREFILL,
  "List loaded models",
  "Список загруженных моделей",
  "Prints every model currently loaded, with its memory footprint.",
  "Печатает все загруженные модели с занимаемой памятью.",
  "modellist", "modellist", "", "", "" },

/* ============================ Chat and players ========================== */

{ "say", "say", G_CHT, R_NET, PREFILL,
  "Send a chat message to everyone",
  "Отправить сообщение всем",
  "Sends the rest of the line to every player on the server.",
  "Отправляет остаток строки всем игрокам на сервере.",
  "say <text>", "say gg", "", "", "" },

{ "say_team", "say_team", G_CHT, R_NET, PREFILL,
  "Send a chat message to your team",
  "Отправить сообщение своей команде",
  "Sends the rest of the line to your team only, in mods that have teams.",
  "Отправляет остаток строки только своей команде, в модах с командами.",
  "say_team <text>", "say_team need armor", "", "", "" },

{ "messagemode", "messagemode", G_CHT, R_SESS, PREFILL,
  "Open the chat prompt",
  "Открыть строку чата",
  "Opens the one-line chat prompt for a message to everyone. Normally bound "
  "to a key rather than typed.",
  "Открывает однострочную строку чата для сообщения всем. Обычно привязывается "
  "к клавише, а не вводится вручную.",
  "messagemode", "messagemode", "", "", "" },

{ "messagemode2", "messagemode2", G_CHT, R_SESS, PREFILL,
  "Open the team chat prompt",
  "Открыть строку командного чата",
  "Opens the one-line chat prompt for a team message.",
  "Открывает однострочную строку чата для сообщения команде.",
  "messagemode2", "messagemode2", "", "", "" },

{ "ignoretext", "ignoretext", G_CHT, R_SESS, PREFILL,
  "Hide chat matching a pattern",
  "Скрыть чат по шаблону",
  "Hides incoming chat lines that match the given text pattern. With no "
  "arguments, prints the current filters.",
  "Скрывает входящие строки чата, подходящие под указанный текстовый шаблон. "
  "Без аргументов печатает текущие фильтры.",
  "ignoretext [match]", "ignoretext *spam*", "", "", "" },

{ "unignoretext", "unignoretext", G_CHT, R_SESS, PREFILL,
  "Remove a chat text filter",
  "Убрать текстовый фильтр чата",
  "Removes a filter previously added with `ignoretext`.",
  "Удаляет фильтр, добавленный ранее командой `ignoretext`.",
  "unignoretext <match>", "unignoretext *spam*", "", "", "" },

{ "ignorenick", "ignorenick", G_CHT, R_SESS, PREFILL,
  "Hide chat from a player",
  "Скрыть чат от игрока",
  "Hides chat from players whose name matches the pattern. With no arguments, "
  "prints the current filters.",
  "Скрывает чат от игроков, чьё имя подходит под шаблон. Без аргументов "
  "печатает текущие фильтры.",
  "ignorenick [nick]", "ignorenick Player", "", "", "" },

{ "unignorenick", "unignorenick", G_CHT, R_SESS, PREFILL,
  "Stop hiding chat from a player",
  "Перестать скрывать чат от игрока",
  "Removes a filter previously added with `ignorenick`.",
  "Удаляет фильтр, добавленный ранее командой `ignorenick`.",
  "unignorenick <nick>", "unignorenick Player", "", "", "" },

{ "userinfo", "userinfo", G_CHT, R_INFO, PREFILL,
  "Show the info string sent to servers",
  "Показать строку информации, отправляемую серверам",
  "Prints your userinfo string — the settings servers and other players can "
  "see, such as name, skin and rate.",
  "Печатает вашу строку userinfo — настройки, которые видят сервер и другие "
  "игроки: имя, скин, rate и прочее.",
  "userinfo", "userinfo", "", "", "" },

/* ============================= Application =============================== */

{ "in_restart", "in_restart", G_APP, R_SESS, PREFILL,
  "Restart the input subsystem",
  "Перезапустить подсистему ввода",
  "Reinitialises keyboard and mouse input. Use it after plugging in a device "
  "or when input settings need to be re-applied.",
  "Заново инициализирует ввод с клавиатуры и мыши. Пригодится после "
  "подключения устройства или когда настройки ввода нужно применить заново.",
  "in_restart", "in_restart", "", "", "" },

{ "net_restart", "net_restart", G_APP, R_SESS, PREFILL,
  "Restart the network subsystem",
  "Перезапустить сетевую подсистему",
  "Closes and reopens the network sockets so changed network settings take "
  "effect. An active connection is lost.",
  "Закрывает и заново открывает сетевые сокеты, чтобы применились изменённые "
  "сетевые настройки. Активное подключение при этом теряется.",
  "net_restart", "net_restart", "", "", "" },

{ "net_stats", "net_stats", G_APP, R_INFO, PREFILL,
  "Show network statistics",
  "Показать сетевую статистику",
  "Prints packet and byte counters for the network layer.",
  "Печатает счётчики пакетов и байтов сетевого уровня.",
  "net_stats", "net_stats", "", "", "" },

{ "lasterror", "lasterror", G_APP, R_INFO, PREFILL,
  "Show the last system error",
  "Показать последнюю системную ошибку",
  "Prints the last operating-system error the engine recorded — the first "
  "thing to check when a file or socket operation failed silently.",
  "Печатает последнюю системную ошибку, зафиксированную движком, — первое, "
  "что стоит посмотреть, если операция с файлом или сокетом молча не удалась.",
  "lasterror", "lasterror", "", "", "" },

{ "quit", "quit", G_APP, R_DEST, PREFILL,
  "Exit the game",
  "Выйти из игры",
  "Shuts the game down and returns to the desktop immediately. Unsaved "
  "single-player progress is lost.",
  "Немедленно завершает игру и возвращает на рабочий стол. Несохранённый "
  "прогресс одиночной игры теряется.",
  "quit", "quit", "", "", "" },

};

#define CMDCAT_COUNT    q_countof(cmdcat)

/* Internal registrations (bind halves, fixtures, menu callbacks, developer
 * diagnostics): never a Browser row, but typed or bound they still get a
 * console / menu hint. */
typedef struct {
    const char *name;
    const char *en_desc;
    const char *ru_desc;    /* UTF-8 */
    const char *syntax;
} cmdhint_t;

/* cmdref[] (player-typed commands outside the curated table above, shown by
 * the Browser after it) and cmdhint[].  GENERATED from
 * tools/data/q2prox_cmd_reference.json by tools/gen_q2prox_cmd_reference.py;
 * tools/check_cmd_info_coverage.py proves every registered command has a row. */
#include "q2prox_cmd_reference.inc"

#define CMDREF_COUNT    q_countof(cmdref)
#define CMDHINT_COUNT   q_countof(cmdhint)

int Q2PX_CmdCatalog_Count(void)
{
    return (int)(CMDCAT_COUNT + CMDREF_COUNT);
}

const q2px_cmdcat_entry_t *Q2PX_CmdCatalog_Get(int index)
{
    if (index < 0 || index >= (int)(CMDCAT_COUNT + CMDREF_COUNT))
        return NULL;
    if (index < (int)CMDCAT_COUNT)
        return &cmdcat[index];
    return &cmdref[index - (int)CMDCAT_COUNT];
}

bool Q2PX_CmdCatalog_Describe(const char *name, bool ru,
                              const char **desc, const char **usage)
{
    if (!name || !name[0])
        return false;
    for (int i = 0; i < Q2PX_CmdCatalog_Count(); i++) {
        const q2px_cmdcat_entry_t *e = Q2PX_CmdCatalog_Get(i);
        if (strcmp(e->name, name))
            continue;
        *desc = ru ? e->ru_desc : e->en_desc;
        *usage = e->syntax;
        return true;
    }
    for (int i = 0; i < (int)CMDHINT_COUNT; i++) {
        if (strcmp(cmdhint[i].name, name))
            continue;
        *desc = ru ? cmdhint[i].ru_desc : cmdhint[i].en_desc;
        *usage = cmdhint[i].syntax;
        return true;
    }
    return false;
}

bool Q2PX_CmdCatalog_Available(const q2px_cmdcat_entry_t *e)
{
    if (!e || !e->name || !e->name[0])
        return false;
    return Cmd_Exists(e->name);
}

unsigned Q2PX_CmdCatalog_Generation(void)
{
    return Cmd_RegistryGeneration();
}

static const char *const group_en[Q2PX_CMDCAT_GROUP_COUNT] = {
    "Configuration and scripts",
    "Keys and console",
    "Files and discovery",
    "Demos and capture",
    "Connection and servers",
    "Video, sound and assets",
    "Chat and players",
    "Application",
    "Visual effects and presets",
    "Game, HUD and timers",
    "Music and voice",
    "Network tools and server browser",
    "Menus, browsers and editors",
    "Local server and game",
    "Bots (OpenTDM-X)",
    "Other registered commands",
};

static const char *const group_ru[Q2PX_CMDCAT_GROUP_COUNT] = {
    "Конфигурация и скрипты",
    "Клавиши и консоль",
    "Файлы и поиск",
    "Демо и снимки",
    "Подключение и серверы",
    "Видео, звук и ресурсы",
    "Чат и игроки",
    "Приложение",
    "Визуальные эффекты и пресеты",
    "Игра, HUD и таймеры",
    "Музыка и голос",
    "Сетевые инструменты и браузер серверов",
    "Меню, браузеры и редакторы",
    "Локальный сервер и игра",
    "Боты (OpenTDM-X)",
    "Другие зарегистрированные команды",
};

static const char *const risk_en[Q2PX_CMDCAT_RISK_COUNT] = {
    "informational",
    "changes session",
    "writes file",
    "destructive/reset",
    "network",
    "not classified",
};

static const char *const risk_ru[Q2PX_CMDCAT_RISK_COUNT] = {
    "информация",
    "меняет сеанс",
    "пишет файл",
    "сброс/потеря",
    "сеть",
    "не классифицирована",
};

const char *Q2PX_CmdCatalog_GroupNameEN(q2px_cmdcat_group_t g)
{
    if (g < 0 || g >= Q2PX_CMDCAT_GROUP_COUNT) return "";
    return group_en[g];
}

const char *Q2PX_CmdCatalog_GroupNameRU(q2px_cmdcat_group_t g)
{
    if (g < 0 || g >= Q2PX_CMDCAT_GROUP_COUNT) return "";
    return group_ru[g];
}

const char *Q2PX_CmdCatalog_RiskNameEN(q2px_cmdcat_risk_t r)
{
    if (r < 0 || r >= Q2PX_CMDCAT_RISK_COUNT) return "";
    return risk_en[r];
}

const char *Q2PX_CmdCatalog_RiskNameRU(q2px_cmdcat_risk_t r)
{
    if (r < 0 || r >= Q2PX_CMDCAT_RISK_COUNT) return "";
    return risk_ru[r];
}
