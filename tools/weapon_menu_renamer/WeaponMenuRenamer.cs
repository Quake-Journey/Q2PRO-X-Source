using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.Linq;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using System.Text.RegularExpressions;
using System.Windows.Forms;

[assembly: AssemblyTitle("Q2PRO-X Weapon Menu Names")]
[assembly: AssemblyProduct("Q2PRO-X Weapon Menu Names")]
[assembly: AssemblyCompany("QuakeJourney")]
[assembly: AssemblyVersion("1.3.0.0")]
[assembly: AssemblyFileVersion("1.3.0.0")]

namespace Q2ProXWeaponMenuRenamer
{
    internal enum InterfaceLanguageMode
    {
        Auto,
        English,
        Russian
    }

    internal static class UiLanguagePolicy
    {
        private const int PrimaryLanguageMask = 0x03ff;
        private const int RussianPrimaryLanguage = 0x19;

        [DllImport("kernel32.dll")]
        private static extern ushort GetUserDefaultUILanguage();

        internal static bool IsRussianUiLanguageId(int languageId)
        {
            return (languageId & PrimaryLanguageMask) == RussianPrimaryLanguage;
        }

        internal static bool IsRussian(InterfaceLanguageMode mode)
        {
            if (mode == InterfaceLanguageMode.Russian)
                return true;
            if (mode == InterfaceLanguageMode.English)
                return false;
            // Exact Q2PRO-X Auto policy: GetUserDefaultUILanguage(), then
            // PRIMARYLANGID(lang) == LANG_RUSSIAN.
            return IsRussianUiLanguageId(GetUserDefaultUILanguage());
        }

        internal static InterfaceLanguageMode Parse(string value)
        {
            if (String.Equals(value, "en", StringComparison.OrdinalIgnoreCase)
                    || String.Equals(value, "english", StringComparison.OrdinalIgnoreCase))
                return InterfaceLanguageMode.English;
            if (String.Equals(value, "ru", StringComparison.OrdinalIgnoreCase)
                    || String.Equals(value, "russian", StringComparison.OrdinalIgnoreCase))
                return InterfaceLanguageMode.Russian;
            return InterfaceLanguageMode.Auto;
        }

        internal static string ToIni(InterfaceLanguageMode mode)
        {
            if (mode == InterfaceLanguageMode.English)
                return "en";
            if (mode == InterfaceLanguageMode.Russian)
                return "ru";
            return "auto";
        }
    }

    internal enum UiString
    {
        WindowTitle, Intro, SettingsGroup, LanguageLabel, LanguageAuto,
        LanguageEnglish, LanguageRussian, GamePathLabel, BrowseButton,
        ApplyPathButton, UseExeFolderButton, FolderDialogDescription,
        RefreshButton, WeaponColumn, RussianNameColumn, EnglishNameColumn,
        ApplyButton, RestoreButton, ResetButton, OpenFolderButton, Note,
        SearchFolderAndCount, SearchFolderOnlyAndCount, NoMenus,
        GridCommitError, EmptyNameError, LongNameError, InvalidNameError,
        InvalidFolderError, ErrorTitle, ApplyCompleteTitle, ApplySummary,
        RestoreCompleteTitle, RestoreSummary, NewBaseline, ReadOnlyFile,
        ChangedFile, UnchangedFile, NoBaseline, AlreadyOriginal,
        ExternalChangeSkipped, RestoredFile
    }

    internal sealed class UiText
    {
        internal readonly InterfaceLanguageMode Mode;
        internal readonly bool IsRussian;

        internal UiText(InterfaceLanguageMode mode)
        {
            Mode = mode;
            IsRussian = UiLanguagePolicy.IsRussian(mode);
        }

        internal string Get(UiString key)
        {
            return IsRussian ? Russian(key) : English(key);
        }

        internal string Format(UiString key, params object[] values)
        {
            return String.Format(Get(key), values);
        }

        private static string English(UiString key)
        {
            switch (key) {
            case UiString.WindowTitle: return "Q2PRO-X Weapon Menu Names v1.3";
            case UiString.Intro: return "Weapon names are replaced intelligently in all visible text in q2pro*.menu, q2pro*.menu2 and q2pro*.menu.ru, preserving grammatical form, number and capitalization. Commands, cvars and setting values are never changed.";
            case UiString.SettingsGroup: return "Settings";
            case UiString.LanguageLabel: return "Interface language:";
            case UiString.LanguageAuto: return "Auto (Windows)";
            case UiString.LanguageEnglish: return "English";
            case UiString.LanguageRussian: return "Russian";
            case UiString.GamePathLabel: return "Quake II folder:";
            case UiString.BrowseButton: return "Browse...";
            case UiString.ApplyPathButton: return "Use this folder";
            case UiString.UseExeFolderButton: return "Use EXE folder";
            case UiString.FolderDialogDescription: return "Select the Quake II folder that contains the game menu files";
            case UiString.RefreshButton: return "Refresh list";
            case UiString.WeaponColumn: return "Weapon";
            case UiString.RussianNameColumn: return "Russian name";
            case UiString.EnglishNameColumn: return "English name";
            case UiString.ApplyButton: return "Save INI and apply";
            case UiString.RestoreButton: return "Restore build names";
            case UiString.ResetButton: return "Reset fields to defaults";
            case UiString.OpenFolderButton: return "Open game folder";
            case UiString.Note: return "INI: {0}\r\nRestore does not delete saved names. After installing a new build, click Apply again.";
            case UiString.SearchFolderAndCount: return "Menu search folder: {0}\r\nMenu files found: {1}";
            case UiString.SearchFolderOnlyAndCount: return "Active game folder: {0}\r\nMenu files found: {1}";
            case UiString.NoMenus: return "No menu files were found. Select your Quake II folder or keep the EXE inside the build.";
            case UiString.GridCommitError: return "The weapon name being edited could not be committed.";
            case UiString.EmptyNameError: return "{0}: the name is empty.";
            case UiString.LongNameError: return "{0}: maximum length is 64 characters.";
            case UiString.InvalidNameError: return "{0}: quotes, backslashes and line breaks are not allowed.";
            case UiString.InvalidFolderError: return "The selected Quake II folder does not exist:\r\n{0}";
            case UiString.ErrorTitle: return "Error";
            case UiString.ApplyCompleteTitle: return "Apply completed";
            case UiString.ApplySummary: return "Files changed: {0}, labels replaced: {1}";
            case UiString.RestoreCompleteTitle: return "Restore completed";
            case UiString.RestoreSummary: return "Files restored: {0}, not overwritten because of a new build or external changes: {1}";
            case UiString.NewBaseline: return "New build baseline: {0}";
            case UiString.ReadOnlyFile: return "Read-only file: {0}";
            case UiString.ChangedFile: return "Changed: {0} (labels: {1})";
            case UiString.UnchangedFile: return "Unchanged: {0}";
            case UiString.NoBaseline: return "No utility baseline: {0}";
            case UiString.AlreadyOriginal: return "Already original: {0}";
            case UiString.ExternalChangeSkipped: return "Skipped (new build or external change): {0}";
            case UiString.RestoredFile: return "Restored: {0}";
            default: throw new ArgumentOutOfRangeException("key");
            }
        }

        private static string Russian(UiString key)
        {
            switch (key) {
            case UiString.WindowTitle: return "Q2PRO-X — названия оружия в меню v1.3";
            case UiString.Intro: return "Названия оружия логически заменяются во всех видимых текстах q2pro*.menu, q2pro*.menu2 и q2pro*.menu.ru: с тем же падежом, числом и регистром. Команды, cvar и значения настроек не меняются.";
            case UiString.SettingsGroup: return "Настройки";
            case UiString.LanguageLabel: return "Язык интерфейса:";
            case UiString.LanguageAuto: return "Авто (Windows)";
            case UiString.LanguageEnglish: return "Английский";
            case UiString.LanguageRussian: return "Русский";
            case UiString.GamePathLabel: return "Папка Quake II:";
            case UiString.BrowseButton: return "Выбрать...";
            case UiString.ApplyPathButton: return "Использовать папку";
            case UiString.UseExeFolderButton: return "Папка с EXE";
            case UiString.FolderDialogDescription: return "Выбери папку Quake II, в которой находятся menu-файлы игры";
            case UiString.RefreshButton: return "Обновить список";
            case UiString.WeaponColumn: return "Оружие";
            case UiString.RussianNameColumn: return "Название RU";
            case UiString.EnglishNameColumn: return "Название EN";
            case UiString.ApplyButton: return "Сохранить INI и применить";
            case UiString.RestoreButton: return "Восстановить названия сборки";
            case UiString.ResetButton: return "Стандартные значения в поля";
            case UiString.OpenFolderButton: return "Открыть папку игры";
            case UiString.Note: return "INI: {0}\r\n«Восстановить» не удаляет сохранённые имена. После новой сборки снова нажми «Применить».";
            case UiString.SearchFolderAndCount: return "Папка поиска меню: {0}\r\nНайдено menu-файлов: {1}";
            case UiString.SearchFolderOnlyAndCount: return "Активная папка игры: {0}\r\nНайдено menu-файлов: {1}";
            case UiString.NoMenus: return "Menu-файлы не найдены. Выбери папку Quake II или оставь EXE внутри сборки.";
            case UiString.GridCommitError: return "Не удалось подтвердить редактируемое название оружия.";
            case UiString.EmptyNameError: return "{0}: название пустое.";
            case UiString.LongNameError: return "{0}: максимум 64 символа.";
            case UiString.InvalidNameError: return "{0}: кавычки, обратный слеш и переводы строк запрещены.";
            case UiString.InvalidFolderError: return "Выбранная папка Quake II не существует:\r\n{0}";
            case UiString.ErrorTitle: return "Ошибка";
            case UiString.ApplyCompleteTitle: return "Применение завершено";
            case UiString.ApplySummary: return "Файлов изменено: {0}, подписей заменено: {1}";
            case UiString.RestoreCompleteTitle: return "Восстановление завершено";
            case UiString.RestoreSummary: return "Файлов восстановлено: {0}, не перезаписано из-за новой сборки или внешних изменений: {1}";
            case UiString.NewBaseline: return "Новая основа сборки: {0}";
            case UiString.ReadOnlyFile: return "Файл только для чтения: {0}";
            case UiString.ChangedFile: return "Изменён: {0} (подписей: {1})";
            case UiString.UnchangedFile: return "Без изменений: {0}";
            case UiString.NoBaseline: return "Нет нашей резервной основы: {0}";
            case UiString.AlreadyOriginal: return "Уже штатный: {0}";
            case UiString.ExternalChangeSkipped: return "Не тронут (новая сборка или внешнее изменение): {0}";
            case UiString.RestoredFile: return "Восстановлен: {0}";
            default: throw new ArgumentOutOfRangeException("key");
            }
        }
    }

    internal sealed class WeaponDef
    {
        internal readonly string Key;
        internal readonly string RuDefault;
        internal readonly string EnDefault;
        internal readonly string[] RuLemmas;
        internal readonly string[] EnAliases;

        internal WeaponDef(string key, string ruDefault, string enDefault,
                           string[] ruLemmas, string[] enAliases)
        {
            Key = key;
            RuDefault = ruDefault;
            EnDefault = enDefault;
            RuLemmas = ruLemmas;
            EnAliases = enAliases;
        }
    }

    internal sealed class WeaponNames
    {
        internal string Ru;
        internal string En;
    }

    internal sealed class AppSettings
    {
        internal InterfaceLanguageMode InterfaceLanguage = InterfaceLanguageMode.Auto;
        internal string GamePath = "";
    }

    internal sealed class AppConfig
    {
        internal AppSettings Settings;
        internal Dictionary<string, WeaponNames> Names;

        internal static AppConfig Defaults()
        {
            return new AppConfig {
                Settings = new AppSettings(),
                Names = Weapons.Defaults()
            };
        }
    }

    internal static class GameLocation
    {
        internal static string Resolve(string storageRoot, string configuredPath)
        {
            string candidate = String.IsNullOrWhiteSpace(configuredPath)
                ? storageRoot
                : Environment.ExpandEnvironmentVariables(configuredPath.Trim().Trim('"'));
            if (!Path.IsPathRooted(candidate))
                candidate = Path.Combine(storageRoot, candidate);
            candidate = Path.GetFullPath(candidate);
            if (File.Exists(candidate))
                candidate = Path.GetDirectoryName(candidate);

            DirectoryInfo directory = new DirectoryInfo(candidate);
            if (directory.Name.Equals("q2pro-x", StringComparison.OrdinalIgnoreCase)
                    && directory.Parent != null
                    && directory.Parent.Name.Equals("baseq2", StringComparison.OrdinalIgnoreCase))
                return directory.Parent.FullName;
            return directory.FullName;
        }
    }

    internal static class Weapons
    {
        internal static readonly WeaponDef[] All = new WeaponDef[] {
            new WeaponDef("Blaster", "Бластер", "Blaster",
                new string[] { "бластер" },
                new string[] { "Blaster" }),
            new WeaponDef("Shotgun", "Дробовик", "Shotgun",
                new string[] { "дробовик" },
                new string[] { "Shotgun" }),
            new WeaponDef("SuperShotgun", "Супер-дробовик", "Super Shotgun",
                new string[] { "супер-дробовик", "супердробовик" },
                new string[] { "Super Shotgun", "Super shotgun", "S.Shotgun" }),
            new WeaponDef("Machinegun", "Пулемёт", "Machinegun",
                new string[] { "пулемёт", "пулемет" },
                new string[] { "Machinegun", "Machine gun" }),
            new WeaponDef("Chaingun", "Чейнган", "Chaingun",
                new string[] { "цепной пулемёт", "цепной пулемет", "чейнган" },
                new string[] { "Chaingun", "Chain gun" }),
            new WeaponDef("HandGrenade", "Граната", "Hand Grenade",
                new string[] { "ручная граната", "граната" },
                new string[] { "Hand Grenade", "Hand grenade", "Grenades" }),
            new WeaponDef("GrenadeLauncher", "Гранатомёт", "Grenade Launcher",
                new string[] { "гранатомёт", "гранатомет" },
                new string[] { "Grenade Launcher", "Grenade launcher" }),
            new WeaponDef("RocketLauncher", "Ракетомёт", "Rocket Launcher",
                new string[] { "ракетомёт", "ракетомет", "ракетница" },
                new string[] { "Rocket Launcher", "Rocket launcher" }),
            new WeaponDef("HyperBlaster", "Гипербластер", "HyperBlaster",
                new string[] { "гипербластер" },
                new string[] { "HyperBlaster", "Hyperblaster", "Hyper Blaster" }),
            new WeaponDef("Railgun", "Рейлган", "Railgun",
                new string[] { "рейлган" },
                new string[] { "Railgun", "Rail gun" }),
            new WeaponDef("BFG10K", "BFG10K", "BFG10K",
                new string[] { "BFG10K", "BFG" },
                new string[] { "BFG10K", "BFG" })
        };

        internal static Dictionary<string, WeaponNames> Defaults()
        {
            Dictionary<string, WeaponNames> result =
                new Dictionary<string, WeaponNames>(StringComparer.OrdinalIgnoreCase);
            foreach (WeaponDef weapon in All) {
                result[weapon.Key] = new WeaponNames {
                    Ru = weapon.RuDefault,
                    En = weapon.EnDefault
                };
            }
            return result;
        }
    }

    internal static class IniStore
    {
        internal const string FileName = "Q2PRO-X Weapon Names.ini";

        internal static AppConfig LoadConfig(string path)
        {
            AppConfig config = AppConfig.Defaults();
            if (!File.Exists(path))
                return config;

            string section = "";
            foreach (string raw in File.ReadAllLines(path, DetectIniEncoding(path))) {
                string line = raw.Trim();
                if (line.Length == 0 || line.StartsWith(";") || line.StartsWith("#"))
                    continue;
                if (line.StartsWith("[") && line.EndsWith("]")) {
                    section = line.Substring(1, line.Length - 2).Trim();
                    continue;
                }
                int eq = line.IndexOf('=');
                if (eq <= 0)
                    continue;
                string key = line.Substring(0, eq).Trim();
                string value = line.Substring(eq + 1).Trim();
                if (section.Equals("General", StringComparison.OrdinalIgnoreCase)) {
                    if (key.Equals("InterfaceLanguage", StringComparison.OrdinalIgnoreCase))
                        config.Settings.InterfaceLanguage = UiLanguagePolicy.Parse(value);
                    else if (key.Equals("GamePath", StringComparison.OrdinalIgnoreCase))
                        config.Settings.GamePath = value;
                    continue;
                }
                if (!config.Names.ContainsKey(section))
                    continue;
                if (key.Equals("ru", StringComparison.OrdinalIgnoreCase) && value.Length != 0)
                    config.Names[section].Ru = value;
                if (key.Equals("en", StringComparison.OrdinalIgnoreCase) && value.Length != 0)
                    config.Names[section].En = value;
            }
            return config;
        }

        internal static Dictionary<string, WeaponNames> Load(string path)
        {
            return LoadConfig(path).Names;
        }

        private static Encoding DetectIniEncoding(string path)
        {
            byte[] bytes = File.ReadAllBytes(path);
            if (bytes.Length >= 3 && bytes[0] == 0xef && bytes[1] == 0xbb && bytes[2] == 0xbf)
                return new UTF8Encoding(true);
            try {
                new UTF8Encoding(false, true).GetString(bytes);
                return new UTF8Encoding(false);
            } catch (DecoderFallbackException) {
                return Encoding.GetEncoding(1251);
            }
        }

        internal static AppConfig LoadOrCreateConfig(string path)
        {
            AppConfig config = LoadConfig(path);
            if (!File.Exists(path))
                SaveConfig(path, config);
            return config;
        }

        internal static Dictionary<string, WeaponNames> LoadOrCreate(string path)
        {
            return LoadOrCreateConfig(path).Names;
        }

        internal static void SaveConfig(string path, AppConfig config)
        {
            StringBuilder text = new StringBuilder();
            text.AppendLine("; Q2PRO-X Weapon Menu Names");
            text.AppendLine("; UTF-8. Stored beside the EXE; keep this file when replacing the utility or game build.");
            text.AppendLine("; UTF-8. Хранится рядом с EXE; сохрани файл при замене утилиты или сборки игры.");
            text.AppendLine("; Restore / Восстановление не удаляет сохранённые настройки и названия.");
            text.AppendLine();
            text.AppendLine("[General]");
            text.Append("InterfaceLanguage=").AppendLine(
                UiLanguagePolicy.ToIni(config.Settings.InterfaceLanguage));
            text.Append("GamePath=").AppendLine(config.Settings.GamePath ?? "");
            text.AppendLine("SearchSubfolders=1");
            foreach (WeaponDef weapon in Weapons.All) {
                WeaponNames names = config.Names[weapon.Key];
                text.AppendLine();
                text.Append('[').Append(weapon.Key).AppendLine("]");
                text.Append("ru=").AppendLine(names.Ru);
                text.Append("en=").AppendLine(names.En);
            }
            AtomicFile.Write(path, new UTF8Encoding(true).GetBytes(text.ToString()));
        }

        internal static void Save(string path, Dictionary<string, WeaponNames> values)
        {
            AppConfig config = AppConfig.Defaults();
            config.Names = values;
            SaveConfig(path, config);
        }
    }

    internal static class AtomicFile
    {
        internal static void Write(string path, byte[] data)
        {
            string directory = Path.GetDirectoryName(path);
            if (String.IsNullOrEmpty(directory))
                directory = ".";
            Directory.CreateDirectory(directory);
            string temp = Path.Combine(directory, "." + Path.GetFileName(path) + ".tmp-" + Guid.NewGuid().ToString("N"));
            string rollback = temp + ".rollback";
            File.WriteAllBytes(temp, data);
            try {
                if (!File.Exists(path)) {
                    File.Move(temp, path);
                    return;
                }
                try {
                    File.Replace(temp, path, rollback, true);
                    if (File.Exists(rollback))
                        File.Delete(rollback);
                } catch (Exception ex) {
                    if (!(ex is IOException) && !(ex is PlatformNotSupportedException))
                        throw;
                    File.Copy(path, rollback, true);
                    try {
                        File.Copy(temp, path, true);
                        File.Delete(temp);
                        File.Delete(rollback);
                    } catch {
                        if (File.Exists(rollback))
                            File.Copy(rollback, path, true);
                        throw;
                    }
                }
            } finally {
                if (File.Exists(temp))
                    File.Delete(temp);
                if (File.Exists(rollback))
                    File.Delete(rollback);
            }
        }
    }

    internal sealed class BaselineEntry
    {
        internal string RelativePath;
        internal byte[] OriginalBytes;
        internal string OriginalHash;
        internal string AppliedHash;
    }

    internal sealed class BaselineState
    {
        internal readonly Dictionary<string, BaselineEntry> Entries =
            new Dictionary<string, BaselineEntry>(StringComparer.OrdinalIgnoreCase);
    }

    internal static class StateStore
    {
        internal const string FileName = ".Q2PRO-X Weapon Menu Names.state";
        private const string Magic = "Q2PXWMN2";

        internal static BaselineState Load(string path)
        {
            BaselineState state = new BaselineState();
            if (!File.Exists(path))
                return state;
            try {
                using (BinaryReader reader = new BinaryReader(File.OpenRead(path), Encoding.UTF8)) {
                    if (reader.ReadString() != Magic)
                        return state;
                    int count = reader.ReadInt32();
                    if (count < 0 || count > 10000)
                        return new BaselineState();
                    for (int i = 0; i < count; i++) {
                        BaselineEntry entry = new BaselineEntry();
                        entry.RelativePath = reader.ReadString();
                        entry.OriginalHash = reader.ReadString();
                        entry.AppliedHash = reader.ReadString();
                        int size = reader.ReadInt32();
                        if (size < 0 || size > 64 * 1024 * 1024)
                            return new BaselineState();
                        entry.OriginalBytes = reader.ReadBytes(size);
                        if (entry.OriginalBytes.Length != size)
                            return new BaselineState();
                        state.Entries[entry.RelativePath] = entry;
                    }
                }
            } catch {
                return new BaselineState();
            }
            return state;
        }

        internal static void Save(string path, BaselineState state)
        {
            string temp = path + ".build-" + Guid.NewGuid().ToString("N");
            try {
                using (BinaryWriter writer = new BinaryWriter(File.Create(temp), Encoding.UTF8)) {
                    writer.Write(Magic);
                    writer.Write(state.Entries.Count);
                    foreach (BaselineEntry entry in state.Entries.Values.OrderBy(e => e.RelativePath,
                                                                                  StringComparer.OrdinalIgnoreCase)) {
                        writer.Write(entry.RelativePath);
                        writer.Write(entry.OriginalHash);
                        writer.Write(entry.AppliedHash);
                        writer.Write(entry.OriginalBytes.Length);
                        writer.Write(entry.OriginalBytes);
                    }
                }
                AtomicFile.Write(path, File.ReadAllBytes(temp));
            } finally {
                if (File.Exists(temp))
                    File.Delete(temp);
            }
            try {
                File.SetAttributes(path, File.GetAttributes(path) | FileAttributes.Hidden);
            } catch { }
        }
    }

    internal sealed class TextEncodingInfo
    {
        internal Encoding Encoding;
        internal byte[] Preamble;
        internal int Offset;
    }

    internal sealed class QuoteSpan
    {
        internal int Start;
        internal int End;
        internal string Value;
        internal bool Ru;
        internal bool Visible;
    }

    internal sealed class AliasMatcher
    {
        internal Regex Regex;
        internal Dictionary<string, AliasMeaning> Meanings;
        internal Dictionary<string, string> DefaultNames;
    }

    internal static class MenuTransformer
    {
        private static readonly HashSet<string> RuDisplayOptions =
            new HashSet<string>(StringComparer.OrdinalIgnoreCase) {
                "--name-ru", "--status-ru", "--items-ru", "--tooltip-ru", "--help-ru"
            };
        private static readonly HashSet<string> EnDisplayOptions =
            new HashSet<string>(StringComparer.OrdinalIgnoreCase) {
                "--name", "--status", "--tooltip", "--help"
            };

        internal static string Decode(byte[] bytes, out TextEncodingInfo info)
        {
            info = new TextEncodingInfo();
            if (bytes.Length >= 3 && bytes[0] == 0xef && bytes[1] == 0xbb && bytes[2] == 0xbf) {
                info.Encoding = new UTF8Encoding(false, true);
                info.Preamble = new byte[] { 0xef, 0xbb, 0xbf };
                info.Offset = 3;
            } else if (bytes.Length >= 2 && bytes[0] == 0xff && bytes[1] == 0xfe) {
                info.Encoding = new UnicodeEncoding(false, false, true);
                info.Preamble = new byte[] { 0xff, 0xfe };
                info.Offset = 2;
            } else if (bytes.Length >= 2 && bytes[0] == 0xfe && bytes[1] == 0xff) {
                info.Encoding = new UnicodeEncoding(true, false, true);
                info.Preamble = new byte[] { 0xfe, 0xff };
                info.Offset = 2;
            } else {
                try {
                    info.Encoding = new UTF8Encoding(false, true);
                    info.Encoding.GetString(bytes);
                } catch (DecoderFallbackException) {
                    info.Encoding = Encoding.GetEncoding(1251);
                }
                info.Preamble = new byte[0];
                info.Offset = 0;
            }
            return info.Encoding.GetString(bytes, info.Offset, bytes.Length - info.Offset);
        }

        internal static byte[] Encode(string text, TextEncodingInfo info)
        {
            byte[] body = info.Encoding.GetBytes(text);
            if (info.Preamble.Length == 0)
                return body;
            byte[] result = new byte[info.Preamble.Length + body.Length];
            Buffer.BlockCopy(info.Preamble, 0, result, 0, info.Preamble.Length);
            Buffer.BlockCopy(body, 0, result, info.Preamble.Length, body.Length);
            return result;
        }

        internal static string Transform(string text, Dictionary<string, WeaponNames> names,
                                         out int replacementCount)
        {
            AliasMatcher ru = BuildMatcher(true);
            AliasMatcher en = BuildMatcher(false);
            replacementCount = 0;
            StringBuilder output = new StringBuilder(text.Length + 256);
            int position = 0;
            while (position < text.Length) {
                int end = position;
                while (end < text.Length && text[end] != '\r' && text[end] != '\n')
                    end++;
                string line = text.Substring(position, end - position);
                output.Append(TransformLine(line, names, ru, en, ref replacementCount));
                if (end < text.Length) {
                    if (text[end] == '\r' && end + 1 < text.Length && text[end + 1] == '\n') {
                        output.Append("\r\n");
                        end += 2;
                    } else {
                        output.Append(text[end]);
                        end++;
                    }
                }
                position = end;
            }
            return output.ToString();
        }

        private static AliasMatcher BuildMatcher(bool ru)
        {
            Dictionary<string, AliasMeaning> meanings =
                new Dictionary<string, AliasMeaning>(StringComparer.OrdinalIgnoreCase);
            Dictionary<string, string> defaultNames =
                new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
            foreach (WeaponDef weapon in Weapons.All) {
                defaultNames[weapon.Key] = ru ? weapon.RuDefault : weapon.EnDefault;
                if (ru) {
                    foreach (string lemma in weapon.RuLemmas)
                        foreach (KeyValuePair<string, RuAnalysis> form in RussianMorphology.GenerateForms(lemma))
                            AddAlias(meanings, form.Key, weapon.Key, form.Value);
                    foreach (string alias in weapon.EnAliases) {
                        RuNumber number = alias.Equals("Grenades", StringComparison.OrdinalIgnoreCase)
                            ? RuNumber.Plural : RuNumber.Singular;
                        AddAlias(meanings, alias, weapon.Key,
                            new RuAnalysis { Number = number, CaseMask = RussianMorphology.AllCasesMask });
                    }
                } else {
                    foreach (string alias in weapon.EnAliases)
                        AddAlias(meanings, alias, weapon.Key, null);
                }
            }
            string pattern = String.Join("|", meanings.Keys.OrderByDescending(a => a.Length)
                .Select(Regex.Escape).ToArray());
            return new AliasMatcher {
                Meanings = meanings,
                DefaultNames = defaultNames,
                Regex = new Regex("(?<![\\p{L}\\p{N}_])(?:" + pattern + ")(?![\\p{L}\\p{N}_])",
                                  RegexOptions.IgnoreCase | RegexOptions.CultureInvariant)
            };
        }

        private static void AddAlias(Dictionary<string, AliasMeaning> meanings, string alias,
                                     string weaponKey, RuAnalysis analysis)
        {
            AliasMeaning meaning;
            if (!meanings.TryGetValue(alias, out meaning)) {
                meaning = new AliasMeaning { WeaponKey = weaponKey };
                meanings[alias] = meaning;
            } else if (!meaning.WeaponKey.Equals(weaponKey, StringComparison.OrdinalIgnoreCase)) {
                throw new InvalidOperationException("Weapon alias collision: " + alias +
                                                    " (" + meaning.WeaponKey + " / " + weaponKey + ")");
            }
            if (analysis == null)
                return;
            RuAnalysis sameNumber = meaning.Analyses.FirstOrDefault(a => a.Number == analysis.Number);
            if (sameNumber == null)
                meaning.Analyses.Add(new RuAnalysis { Number = analysis.Number, CaseMask = analysis.CaseMask });
            else
                sameNumber.CaseMask |= analysis.CaseMask;
        }

        private static string TransformLine(string line, Dictionary<string, WeaponNames> names,
                                            AliasMatcher ru, AliasMatcher en,
                                            ref int replacementCount)
        {
            List<QuoteSpan> spans = ParseQuotes(line);
            if (spans.Count == 0)
                return line;
            MarkVisible(line, spans);
            StringBuilder result = new StringBuilder(line);
            for (int i = spans.Count - 1; i >= 0; i--) {
                QuoteSpan span = spans[i];
                if (!span.Visible)
                    continue;
                string changed = ReplaceWeaponTerms(span.Value, span.Ru ? ru : en,
                                                    names, span.Ru, ref replacementCount);
                if (changed == span.Value)
                    continue;
                result.Remove(span.Start, span.End - span.Start);
                result.Insert(span.Start, changed);
            }
            return result.ToString();
        }

        private static string ReplaceWeaponTerms(string value, AliasMatcher matcher,
                                                 Dictionary<string, WeaponNames> names, bool ru,
                                                 ref int replacementCount)
        {
            int local = 0;
            string result = matcher.Regex.Replace(value, delegate(Match match) {
                AliasMeaning meaning;
                if (!matcher.Meanings.TryGetValue(match.Value, out meaning))
                    return match.Value;
                string weaponKey = meaning.WeaponKey;
                string target = ru ? names[weaponKey].Ru : names[weaponKey].En;
                // Leave every untouched weapon exactly as authored in this build,
                // including alternate spellings and grammatical forms.
                if (target.Equals(matcher.DefaultNames[weaponKey], StringComparison.Ordinal))
                    return match.Value;
                if (RussianMorphology.IsProtectedCommandOccurrence(value, match))
                    return match.Value;
                if (ru) {
                    RuAnalysis analysis = RussianMorphology.ResolveAnalysis(value, match, meaning);
                    RuCase grammaticalCase = RuCase.Nominative;
                    for (int i = 0; i < 6; i++)
                        if ((analysis.CaseMask & (1 << i)) != 0) {
                            grammaticalCase = (RuCase)i;
                            break;
                        }
                    target = RussianMorphology.InflectPhrase(target, grammaticalCase, analysis.Number);
                }
                target = RussianMorphology.ApplySourceCasing(match.Value, target, value, match.Index);
                if (target.Equals(match.Value, StringComparison.Ordinal))
                    return match.Value;
                local++;
                return target;
            });
            if (ru)
                result = RussianMorphology.FixPrepositions(result);
            replacementCount += local;
            return result;
        }

        private static List<QuoteSpan> ParseQuotes(string line)
        {
            List<QuoteSpan> spans = new List<QuoteSpan>();
            for (int i = 0; i < line.Length; i++) {
                if (line[i] != '"')
                    continue;
                int start = i + 1;
                i++;
                bool escaped = false;
                StringBuilder value = new StringBuilder();
                for (; i < line.Length; i++) {
                    char c = line[i];
                    if (escaped) {
                        value.Append(c);
                        escaped = false;
                    } else if (c == '\\') {
                        value.Append(c);
                        escaped = true;
                    } else if (c == '"') {
                        spans.Add(new QuoteSpan { Start = start, End = i, Value = value.ToString() });
                        break;
                    } else {
                        value.Append(c);
                    }
                }
            }
            return spans;
        }

        private static string FirstWord(string line)
        {
            Match match = Regex.Match(line, @"^\s*([^\s]+)");
            return match.Success ? match.Groups[1].Value : "";
        }

        private static string OptionBefore(string line, int quoteStart)
        {
            string prefix = line.Substring(0, Math.Max(0, quoteStart - 1));
            Match match = Regex.Match(prefix, @"(--[A-Za-z0-9_-]+)\s*$");
            return match.Success ? match.Groups[1].Value : "";
        }

        private static void MarkVisible(string line, List<QuoteSpan> spans)
        {
            string command = FirstWord(line);
            if (command.Equals("item-ru", StringComparison.OrdinalIgnoreCase)) {
                if (spans.Count > 0) { spans[0].Visible = true; spans[0].Ru = false; }
                if (spans.Count > 1) { spans[1].Visible = true; spans[1].Ru = true; }
                return;
            }
            if (command.Equals("items-ru", StringComparison.OrdinalIgnoreCase)) {
                if (spans.Count > 0) { spans[0].Visible = true; spans[0].Ru = false; }
                if (spans.Count > 1) { spans[1].Visible = true; spans[1].Ru = true; }
                return;
            }
            if (command.Equals("title-ru", StringComparison.OrdinalIgnoreCase)) {
                spans[0].Visible = true;
                spans[0].Ru = true;
                return;
            }
            if (command.Equals("title", StringComparison.OrdinalIgnoreCase)) {
                spans[0].Visible = true;
                spans[0].Ru = false;
                return;
            }

            bool englishMarked = false;
            foreach (QuoteSpan span in spans) {
                string option = OptionBefore(line, span.Start);
                if (RuDisplayOptions.Contains(option)) {
                    span.Visible = true;
                    span.Ru = true;
                    continue;
                }
                if (EnDisplayOptions.Contains(option)) {
                    span.Visible = true;
                    span.Ru = false;
                    if (option.Equals("--name", StringComparison.OrdinalIgnoreCase))
                        englishMarked = true;
                    continue;
                }
                if (option.StartsWith("--", StringComparison.Ordinal))
                    continue;
                if (!englishMarked) {
                    span.Visible = true;
                    span.Ru = false;
                    englishMarked = true;
                }
            }
        }
    }

    internal sealed class OperationResult
    {
        internal int FoundFiles;
        internal int ChangedFiles;
        internal int Replacements;
        internal int RestoredFiles;
        internal int SkippedFiles;
        internal readonly List<string> Lines = new List<string>();
    }

    internal static class RenamerEngine
    {
        private static readonly Regex MenuName =
            new Regex(@"^q2pro.*\.menu(?:2|\.ru)?$", RegexOptions.IgnoreCase | RegexOptions.CultureInvariant);

        internal static List<string> FindMenus(string root)
        {
            List<string> files = new List<string>();
            Stack<string> pending = new Stack<string>();
            pending.Push(root);
            while (pending.Count != 0) {
                string directory = pending.Pop();
                try {
                    foreach (string file in Directory.GetFiles(directory)) {
                        if (MenuName.IsMatch(Path.GetFileName(file)))
                            files.Add(Path.GetFullPath(file));
                    }
                    foreach (string child in Directory.GetDirectories(directory)) {
                        DirectoryInfo info = new DirectoryInfo(child);
                        if ((info.Attributes & FileAttributes.ReparsePoint) != 0)
                            continue;
                        string name = info.Name;
                        if (name.Equals(".git", StringComparison.OrdinalIgnoreCase) ||
                            name.Equals("demos", StringComparison.OrdinalIgnoreCase) ||
                            name.Equals("condumps", StringComparison.OrdinalIgnoreCase))
                            continue;
                        pending.Push(child);
                    }
                } catch (UnauthorizedAccessException) {
                } catch (IOException) {
                }
            }
            files.Sort(StringComparer.OrdinalIgnoreCase);
            return files;
        }

        internal static OperationResult Apply(string root, string statePath,
                                              Dictionary<string, WeaponNames> names)
        {
            return Apply(root, statePath, names, new UiText(InterfaceLanguageMode.Russian));
        }

        internal static OperationResult Apply(string root, string statePath,
                                              Dictionary<string, WeaponNames> names,
                                              UiText ui)
        {
            OperationResult result = new OperationResult();
            BaselineState state = StateStore.Load(statePath);
            List<string> files = FindMenus(root);
            result.FoundFiles = files.Count;
            HashSet<string> live = new HashSet<string>(StringComparer.OrdinalIgnoreCase);

            foreach (string file in files) {
                string relative = RelativePath(root, file);
                live.Add(relative);
                byte[] current = File.ReadAllBytes(file);
                string currentHash = Hash(current);
                BaselineEntry entry;
                byte[] baseline;
                if (state.Entries.TryGetValue(relative, out entry) &&
                    (currentHash.Equals(entry.AppliedHash, StringComparison.OrdinalIgnoreCase) ||
                     currentHash.Equals(entry.OriginalHash, StringComparison.OrdinalIgnoreCase))) {
                    baseline = entry.OriginalBytes;
                } else {
                    baseline = current;
                    entry = new BaselineEntry { RelativePath = relative };
                    result.Lines.Add(ui.Format(UiString.NewBaseline, relative));
                }

                TextEncodingInfo encoding;
                string text = MenuTransformer.Decode(baseline, out encoding);
                int replacements;
                string changed = MenuTransformer.Transform(text, names, out replacements);
                byte[] output = MenuTransformer.Encode(changed, encoding);

                entry.OriginalBytes = baseline;
                entry.OriginalHash = Hash(baseline);
                entry.AppliedHash = Hash(output);
                state.Entries[relative] = entry;
                result.Replacements += replacements;

                if (!current.SequenceEqual(output)) {
                    if ((File.GetAttributes(file) & FileAttributes.ReadOnly) != 0)
                        throw new IOException(ui.Format(UiString.ReadOnlyFile, file));
                    AtomicFile.Write(file, output);
                    result.ChangedFiles++;
                    result.Lines.Add(ui.Format(UiString.ChangedFile, relative, replacements));
                } else {
                    result.Lines.Add(ui.Format(UiString.UnchangedFile, relative));
                }
            }

            foreach (string stale in state.Entries.Keys.Where(k => !live.Contains(k)).ToArray())
                state.Entries.Remove(stale);
            StateStore.Save(statePath, state);
            return result;
        }

        internal static OperationResult Restore(string root, string statePath)
        {
            return Restore(root, statePath, new UiText(InterfaceLanguageMode.Russian));
        }

        internal static OperationResult Restore(string root, string statePath, UiText ui)
        {
            OperationResult result = new OperationResult();
            BaselineState state = StateStore.Load(statePath);
            List<string> files = FindMenus(root);
            result.FoundFiles = files.Count;

            foreach (string file in files) {
                string relative = RelativePath(root, file);
                BaselineEntry entry;
                if (!state.Entries.TryGetValue(relative, out entry)) {
                    result.Lines.Add(ui.Format(UiString.NoBaseline, relative));
                    continue;
                }
                byte[] current = File.ReadAllBytes(file);
                string currentHash = Hash(current);
                if (currentHash.Equals(entry.OriginalHash, StringComparison.OrdinalIgnoreCase)) {
                    result.Lines.Add(ui.Format(UiString.AlreadyOriginal, relative));
                    entry.AppliedHash = entry.OriginalHash;
                    continue;
                }
                if (!currentHash.Equals(entry.AppliedHash, StringComparison.OrdinalIgnoreCase)) {
                    // A new build or a manual edit replaced our exact output. Never overwrite it.
                    entry.OriginalBytes = current;
                    entry.OriginalHash = currentHash;
                    entry.AppliedHash = currentHash;
                    result.SkippedFiles++;
                    result.Lines.Add(ui.Format(UiString.ExternalChangeSkipped, relative));
                    continue;
                }
                if ((File.GetAttributes(file) & FileAttributes.ReadOnly) != 0)
                    throw new IOException(ui.Format(UiString.ReadOnlyFile, file));
                AtomicFile.Write(file, entry.OriginalBytes);
                entry.AppliedHash = entry.OriginalHash;
                result.RestoredFiles++;
                result.Lines.Add(ui.Format(UiString.RestoredFile, relative));
            }
            StateStore.Save(statePath, state);
            return result;
        }

        internal static string Hash(byte[] data)
        {
            using (SHA256 sha = SHA256.Create())
                return BitConverter.ToString(sha.ComputeHash(data)).Replace("-", "");
        }

        internal static string RelativePath(string root, string path)
        {
            Uri rootUri = new Uri(AppendSeparator(Path.GetFullPath(root)));
            Uri pathUri = new Uri(Path.GetFullPath(path));
            return Uri.UnescapeDataString(rootUri.MakeRelativeUri(pathUri).ToString())
                      .Replace('/', Path.DirectorySeparatorChar);
        }

        private static string AppendSeparator(string path)
        {
            if (!path.EndsWith(Path.DirectorySeparatorChar.ToString()))
                return path + Path.DirectorySeparatorChar;
            return path;
        }
    }

    internal sealed class MainForm : Form
    {
        private string root;
        private readonly string storageRoot;
        private readonly string iniPath;
        private readonly string statePath;
        private readonly AppSettings settings;
        private UiText ui;
        private bool changingLanguage;
        private readonly Label intro;
        private readonly GroupBox settingsGroup;
        private readonly Label languageLabel;
        private readonly ComboBox languageCombo;
        private readonly Label gamePathLabel;
        private readonly TextBox gamePathBox;
        private readonly Button browseButton;
        private readonly Button applyPathButton;
        private readonly Button useExeFolderButton;
        private readonly DataGridView grid;
        private readonly Label foundLabel;
        private readonly Button refreshButton;
        private readonly Button applyButton;
        private readonly Button restoreButton;
        private readonly Button resetButton;
        private readonly Button folderButton;
        private readonly TextBox log;
        private readonly Label note;

        internal MainForm(string rootPath, string storageRootPath)
        {
            storageRoot = Path.GetFullPath(storageRootPath);
            iniPath = Path.Combine(storageRoot, IniStore.FileName);
            statePath = Path.Combine(storageRoot, StateStore.FileName);
            AppConfig config = IniStore.LoadOrCreateConfig(iniPath);
            settings = config.Settings;
            ui = new UiText(settings.InterfaceLanguage);
            root = String.IsNullOrWhiteSpace(settings.GamePath)
                ? Path.GetFullPath(rootPath)
                : GameLocation.Resolve(storageRoot, settings.GamePath);

            StartPosition = FormStartPosition.CenterScreen;
            MinimumSize = new Size(900, 720);
            Size = new Size(1040, 820);
            Font = new Font("Segoe UI", 9F);
            AutoScaleMode = AutoScaleMode.Dpi;

            TableLayoutPanel layout = new TableLayoutPanel();
            layout.Dock = DockStyle.Fill;
            layout.Padding = new Padding(12);
            layout.ColumnCount = 1;
            layout.RowCount = 7;
            layout.RowStyles.Add(new RowStyle(SizeType.AutoSize));
            layout.RowStyles.Add(new RowStyle(SizeType.AutoSize));
            layout.RowStyles.Add(new RowStyle(SizeType.AutoSize));
            layout.RowStyles.Add(new RowStyle(SizeType.Percent, 62));
            layout.RowStyles.Add(new RowStyle(SizeType.AutoSize));
            layout.RowStyles.Add(new RowStyle(SizeType.Percent, 38));
            layout.RowStyles.Add(new RowStyle(SizeType.AutoSize));
            Controls.Add(layout);

            intro = new Label();
            intro.AutoSize = true;
            intro.MaximumSize = new Size(980, 0);
            layout.Controls.Add(intro, 0, 0);

            settingsGroup = new GroupBox();
            settingsGroup.Dock = DockStyle.Top;
            settingsGroup.AutoSize = true;
            settingsGroup.Padding = new Padding(10);
            TableLayoutPanel settingsLayout = new TableLayoutPanel();
            settingsLayout.Dock = DockStyle.Top;
            settingsLayout.AutoSize = true;
            settingsLayout.ColumnCount = 5;
            settingsLayout.RowCount = 2;
            settingsLayout.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
            settingsLayout.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
            settingsLayout.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
            settingsLayout.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
            settingsLayout.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
            settingsGroup.Controls.Add(settingsLayout);

            languageLabel = new Label();
            languageLabel.AutoSize = true;
            languageLabel.Anchor = AnchorStyles.Left;
            languageLabel.Margin = new Padding(3, 7, 10, 7);
            languageCombo = new ComboBox();
            languageCombo.DropDownStyle = ComboBoxStyle.DropDownList;
            languageCombo.Width = 220;
            languageCombo.Anchor = AnchorStyles.Left;
            languageCombo.SelectedIndexChanged += delegate {
                if (!changingLanguage && languageCombo.SelectedIndex >= 0)
                    ChooseLanguage((InterfaceLanguageMode)languageCombo.SelectedIndex);
            };
            settingsLayout.Controls.Add(languageLabel, 0, 0);
            settingsLayout.Controls.Add(languageCombo, 1, 0);
            settingsLayout.SetColumnSpan(languageCombo, 4);

            gamePathLabel = new Label();
            gamePathLabel.AutoSize = true;
            gamePathLabel.Anchor = AnchorStyles.Left;
            gamePathLabel.Margin = new Padding(3, 7, 10, 7);
            gamePathBox = new TextBox();
            gamePathBox.Dock = DockStyle.Fill;
            gamePathBox.Text = settings.GamePath ?? "";
            browseButton = MakePlainButton();
            applyPathButton = MakePlainButton();
            useExeFolderButton = MakePlainButton();
            browseButton.Click += delegate { BrowseForGameFolder(); };
            applyPathButton.Click += delegate { ApplyConfiguredPath(true); };
            useExeFolderButton.Click += delegate { UseExeFolder(); };
            settingsLayout.Controls.Add(gamePathLabel, 0, 1);
            settingsLayout.Controls.Add(gamePathBox, 1, 1);
            settingsLayout.Controls.Add(browseButton, 2, 1);
            settingsLayout.Controls.Add(applyPathButton, 3, 1);
            settingsLayout.Controls.Add(useExeFolderButton, 4, 1);
            layout.Controls.Add(settingsGroup, 0, 1);

            TableLayoutPanel pathRow = new TableLayoutPanel();
            pathRow.Dock = DockStyle.Top;
            pathRow.AutoSize = true;
            pathRow.ColumnCount = 2;
            pathRow.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
            pathRow.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
            foundLabel = new Label();
            foundLabel.AutoSize = true;
            foundLabel.Padding = new Padding(0, 8, 0, 8);
            refreshButton = MakePlainButton();
            refreshButton.Click += delegate { RefreshFound(); };
            pathRow.Controls.Add(foundLabel, 0, 0);
            pathRow.Controls.Add(refreshButton, 1, 0);
            layout.Controls.Add(pathRow, 0, 2);

            grid = new DataGridView();
            grid.Dock = DockStyle.Fill;
            grid.AllowUserToAddRows = false;
            grid.AllowUserToDeleteRows = false;
            grid.AllowUserToResizeRows = false;
            grid.RowHeadersVisible = false;
            grid.AutoSizeColumnsMode = DataGridViewAutoSizeColumnsMode.Fill;
            grid.SelectionMode = DataGridViewSelectionMode.CellSelect;
            grid.MultiSelect = false;
            grid.Columns.Add(new DataGridViewTextBoxColumn {
                Name = "weapon", ReadOnly = true, FillWeight = 35
            });
            grid.Columns.Add(new DataGridViewTextBoxColumn {
                Name = "ru", FillWeight = 65
            });
            grid.Columns.Add(new DataGridViewTextBoxColumn {
                Name = "en", FillWeight = 65
            });
            layout.Controls.Add(grid, 0, 3);

            FlowLayoutPanel buttons = new FlowLayoutPanel();
            buttons.Dock = DockStyle.Top;
            buttons.AutoSize = true;
            buttons.WrapContents = true;
            applyButton = MakeActionButton(Color.FromArgb(34, 120, 70));
            restoreButton = MakeActionButton(Color.FromArgb(130, 75, 35));
            resetButton = MakeActionButton(SystemColors.ControlDarkDark);
            folderButton = MakeActionButton(SystemColors.ControlDarkDark);
            applyButton.Click += delegate { ApplyNames(); };
            restoreButton.Click += delegate { RestoreNames(); };
            resetButton.Click += delegate { LoadGrid(Weapons.Defaults()); SaveConfigFromGrid(); };
            folderButton.Click += delegate { Process.Start("explorer.exe", root); };
            buttons.Controls.Add(applyButton);
            buttons.Controls.Add(restoreButton);
            buttons.Controls.Add(resetButton);
            buttons.Controls.Add(folderButton);
            layout.Controls.Add(buttons, 0, 4);

            log = new TextBox();
            log.Dock = DockStyle.Fill;
            log.Multiline = true;
            log.ReadOnly = true;
            log.ScrollBars = ScrollBars.Both;
            log.WordWrap = false;
            log.Font = new Font("Consolas", 9F);
            layout.Controls.Add(log, 0, 5);

            note = new Label();
            note.AutoSize = true;
            layout.Controls.Add(note, 0, 6);

            LoadGrid(config.Names);
            ApplyLanguage();
            RefreshFound();
            FormClosing += delegate { try { SaveConfigFromGrid(); } catch { } };
        }

        private static Button MakePlainButton()
        {
            Button button = new Button();
            button.AutoSize = true;
            button.Padding = new Padding(6, 2, 6, 2);
            return button;
        }

        private static Button MakeActionButton(Color backColor)
        {
            Button button = new Button();
            button.AutoSize = true;
            button.Padding = new Padding(8, 4, 8, 4);
            button.BackColor = backColor;
            button.ForeColor = Color.White;
            button.FlatStyle = FlatStyle.Flat;
            return button;
        }

        private void ApplyLanguage()
        {
            ui = new UiText(settings.InterfaceLanguage);
            Text = ui.Get(UiString.WindowTitle);
            intro.Text = ui.Get(UiString.Intro);
            settingsGroup.Text = ui.Get(UiString.SettingsGroup);
            languageLabel.Text = ui.Get(UiString.LanguageLabel);
            gamePathLabel.Text = ui.Get(UiString.GamePathLabel);
            browseButton.Text = ui.Get(UiString.BrowseButton);
            applyPathButton.Text = ui.Get(UiString.ApplyPathButton);
            useExeFolderButton.Text = ui.Get(UiString.UseExeFolderButton);
            refreshButton.Text = ui.Get(UiString.RefreshButton);
            grid.Columns["weapon"].HeaderText = ui.Get(UiString.WeaponColumn);
            grid.Columns["ru"].HeaderText = ui.Get(UiString.RussianNameColumn);
            grid.Columns["en"].HeaderText = ui.Get(UiString.EnglishNameColumn);
            applyButton.Text = ui.Get(UiString.ApplyButton);
            restoreButton.Text = ui.Get(UiString.RestoreButton);
            resetButton.Text = ui.Get(UiString.ResetButton);
            folderButton.Text = ui.Get(UiString.OpenFolderButton);
            note.Text = ui.Format(UiString.Note, iniPath);

            changingLanguage = true;
            try {
                languageCombo.Items.Clear();
                languageCombo.Items.Add(ui.Get(UiString.LanguageAuto));
                languageCombo.Items.Add(ui.Get(UiString.LanguageEnglish));
                languageCombo.Items.Add(ui.Get(UiString.LanguageRussian));
                languageCombo.SelectedIndex = (int)settings.InterfaceLanguage;
            } finally {
                changingLanguage = false;
            }
            RefreshFoundLabelOnly();
        }

        private void ChooseLanguage(InterfaceLanguageMode mode)
        {
            settings.InterfaceLanguage = mode;
            ApplyLanguage();
            SaveConfigFromGrid();
            RefreshFound();
        }

        private void BrowseForGameFolder()
        {
            using (FolderBrowserDialog dialog = new FolderBrowserDialog()) {
                dialog.Description = ui.Get(UiString.FolderDialogDescription);
                dialog.ShowNewFolderButton = false;
                dialog.SelectedPath = Directory.Exists(root) ? root : storageRoot;
                if (dialog.ShowDialog(this) != DialogResult.OK)
                    return;
                gamePathBox.Text = dialog.SelectedPath;
                ApplyConfiguredPath(true);
            }
        }

        private bool ApplyConfiguredPath(bool showError)
        {
            try {
                string configured = gamePathBox.Text.Trim();
                string resolved = GameLocation.Resolve(storageRoot, configured);
                if (!Directory.Exists(resolved))
                    throw new DirectoryNotFoundException(ui.Format(UiString.InvalidFolderError, resolved));
                settings.GamePath = configured;
                root = resolved;
                SaveConfigFromGrid();
                RefreshFound();
                return true;
            } catch (Exception ex) {
                if (showError)
                    MessageBox.Show(this, ex.Message, ui.Get(UiString.ErrorTitle),
                                    MessageBoxButtons.OK, MessageBoxIcon.Error);
                return false;
            }
        }

        private void UseExeFolder()
        {
            settings.GamePath = "";
            gamePathBox.Text = "";
            root = GameLocation.Resolve(storageRoot, "");
            SaveConfigFromGrid();
            RefreshFound();
        }

        private void LoadGrid(Dictionary<string, WeaponNames> values)
        {
            grid.Rows.Clear();
            foreach (WeaponDef weapon in Weapons.All) {
                int row = grid.Rows.Add(weapon.EnDefault, values[weapon.Key].Ru, values[weapon.Key].En);
                grid.Rows[row].Tag = weapon.Key;
            }
        }

        private Dictionary<string, WeaponNames> ReadGrid()
        {
            if (grid.IsCurrentCellInEditMode && !grid.EndEdit())
                throw new InvalidOperationException(ui.Get(UiString.GridCommitError));
            Dictionary<string, WeaponNames> values = Weapons.Defaults();
            foreach (DataGridViewRow row in grid.Rows) {
                string key = (string)row.Tag;
                string ru = Convert.ToString(row.Cells["ru"].Value).Trim();
                string en = Convert.ToString(row.Cells["en"].Value).Trim();
                ValidateName(ru, key + " RU");
                ValidateName(en, key + " EN");
                values[key] = new WeaponNames { Ru = ru, En = en };
            }
            return values;
        }

#if SELF_TEST
        internal bool SelfTestReadsActiveCellEdit(string value)
        {
            DataGridViewRow row = grid.Rows.Cast<DataGridViewRow>()
                .First(r => String.Equals((string)r.Tag, "Machinegun", StringComparison.OrdinalIgnoreCase));
            grid.CurrentCell = row.Cells["ru"];
            if (!grid.BeginEdit(true))
                throw new InvalidOperationException("SELF-TEST FAIL: could not begin grid edit");
            TextBox editing = grid.EditingControl as TextBox;
            if (editing == null)
                throw new InvalidOperationException("SELF-TEST FAIL: missing grid editing control");
            editing.Text = value;
            return ReadGrid()["Machinegun"].Ru == value;
        }

        internal string SelfTestUiSnapshot()
        {
            return languageLabel.Text + "|" + gamePathLabel.Text + "|" + browseButton.Text + "|" +
                   applyPathButton.Text + "|" + applyButton.Text + "|" + Text;
        }

        internal void SelfTestChooseLanguage(InterfaceLanguageMode mode)
        {
            ChooseLanguage(mode);
        }

        internal string SelfTestSearchRoot { get { return root; } }

        internal bool SelfTestSetGamePath(string value)
        {
            gamePathBox.Text = value;
            return ApplyConfiguredPath(false);
        }

        internal void SelfTestUseExeFolder()
        {
            UseExeFolder();
        }
#endif

        private void ValidateName(string value, string field)
        {
            if (value.Length == 0)
                throw new InvalidOperationException(ui.Format(UiString.EmptyNameError, field));
            if (value.Length > 64)
                throw new InvalidOperationException(ui.Format(UiString.LongNameError, field));
            if (value.IndexOfAny(new char[] { '"', '\\', '\r', '\n', '\0' }) >= 0)
                throw new InvalidOperationException(ui.Format(UiString.InvalidNameError, field));
        }

        private void SaveConfigFromGrid()
        {
            IniStore.SaveConfig(iniPath, new AppConfig { Settings = settings, Names = ReadGrid() });
        }

        private void RefreshFound()
        {
            List<string> files = RenamerEngine.FindMenus(root);
            foundLabel.Text = ui.Format(UiString.SearchFolderAndCount, root, files.Count);
            log.Text = files.Count == 0
                ? ui.Get(UiString.NoMenus)
                : String.Join(Environment.NewLine, files.Select(f => RenamerEngine.RelativePath(root, f)).ToArray());
        }

        private void ApplyNames()
        {
            try {
                Dictionary<string, WeaponNames> names = ReadGrid();
                IniStore.SaveConfig(iniPath, new AppConfig { Settings = settings, Names = names });
                OperationResult result = RenamerEngine.Apply(root, statePath, names, ui);
                ShowResult(ui.Get(UiString.ApplyCompleteTitle), result,
                    ui.Format(UiString.ApplySummary, result.ChangedFiles, result.Replacements));
            } catch (Exception ex) {
                MessageBox.Show(this, ex.Message, ui.Get(UiString.ErrorTitle), MessageBoxButtons.OK, MessageBoxIcon.Error);
            }
        }

        private void RestoreNames()
        {
            try {
                OperationResult result = RenamerEngine.Restore(root, statePath, ui);
                ShowResult(ui.Get(UiString.RestoreCompleteTitle), result,
                    ui.Format(UiString.RestoreSummary, result.RestoredFiles, result.SkippedFiles));
            } catch (Exception ex) {
                MessageBox.Show(this, ex.Message, ui.Get(UiString.ErrorTitle), MessageBoxButtons.OK, MessageBoxIcon.Error);
            }
        }

        private void ShowResult(string title, OperationResult result, string summary)
        {
            log.Text = summary + Environment.NewLine + Environment.NewLine +
                       String.Join(Environment.NewLine, result.Lines.ToArray());
            MessageBox.Show(this, summary, title, MessageBoxButtons.OK, MessageBoxIcon.Information);
            RefreshFoundLabelOnly();
        }

        private void RefreshFoundLabelOnly()
        {
            int count = RenamerEngine.FindMenus(root).Count;
            foundLabel.Text = ui.Format(UiString.SearchFolderOnlyAndCount, root, count);
        }
    }

#if SELF_TEST
    internal static class SelfTest
    {
        internal static void Run()
        {
            Assert(UiLanguagePolicy.IsRussianUiLanguageId(0x0419),
                   "Auto recognizes Russian Windows UI language");
            Assert(UiLanguagePolicy.IsRussianUiLanguageId(0x0819),
                   "Auto recognizes Russian by PRIMARYLANGID, regardless of sublanguage");
            Assert(!UiLanguagePolicy.IsRussianUiLanguageId(0x0409),
                   "Auto keeps English for a non-Russian Windows UI language");

            foreach (UiString key in Enum.GetValues(typeof(UiString))) {
                Assert(!String.IsNullOrWhiteSpace(new UiText(InterfaceLanguageMode.English).Get(key)),
                       "English UI catalog contains " + key);
                Assert(!String.IsNullOrWhiteSpace(new UiText(InterfaceLanguageMode.Russian).Get(key)),
                       "Russian UI catalog contains " + key);
            }

            string uiRoot = Path.Combine(Path.GetTempPath(),
                "q2prox-weapon-menu-ui-" + Guid.NewGuid().ToString("N"));
            Directory.CreateDirectory(uiRoot);
            try {
                AppConfig uiConfig = AppConfig.Defaults();
                uiConfig.Settings.InterfaceLanguage = InterfaceLanguageMode.English;
                IniStore.SaveConfig(Path.Combine(uiRoot, IniStore.FileName), uiConfig);
                using (MainForm form = new MainForm(uiRoot, uiRoot)) {
                    Assert(form.SelfTestUiSnapshot().Contains("Interface language:|Quake II folder:|Browse..."),
                           "English interface is loaded from the shared INI");
                    form.SelfTestChooseLanguage(InterfaceLanguageMode.Russian);
                    Assert(form.SelfTestUiSnapshot().Contains("Язык интерфейса:|Папка Quake II:|Выбрать..."),
                           "language switching updates the complete visible UI immediately");
                }
                Assert(IniStore.LoadConfig(Path.Combine(uiRoot, IniStore.FileName))
                           .Settings.InterfaceLanguage == InterfaceLanguageMode.Russian,
                       "chosen interface language persists in the shared INI");
            } finally {
                try { Directory.Delete(uiRoot, true); } catch { }
            }

            string settingsRoot = Path.Combine(Path.GetTempPath(),
                "q2prox-weapon-menu-settings-" + Guid.NewGuid().ToString("N"));
            Directory.CreateDirectory(settingsRoot);
            try {
                string settingsIni = Path.Combine(settingsRoot, IniStore.FileName);
                AppConfig configured = AppConfig.Defaults();
                configured.Settings.InterfaceLanguage = InterfaceLanguageMode.English;
                configured.Settings.GamePath = @"C:\Games\Quake II";
                configured.Names["Chaingun"] = new WeaponNames {
                    Ru = "Тестерган", En = "Tester Gun"
                };
                IniStore.SaveConfig(settingsIni, configured);
                AppConfig loaded = IniStore.LoadConfig(settingsIni);
                Assert(loaded.Settings.InterfaceLanguage == InterfaceLanguageMode.English,
                       "interface language round-trips in the shared INI");
                Assert(loaded.Settings.GamePath == @"C:\Games\Quake II",
                       "Quake II path round-trips in the shared INI");
                Assert(loaded.Names["Chaingun"].En == "Tester Gun",
                       "settings and weapon names coexist in the shared INI");
            } finally {
                try { Directory.Delete(settingsRoot, true); } catch { }
            }

            string pathRoot = Path.Combine(Path.GetTempPath(),
                "q2prox-weapon-menu-path-" + Guid.NewGuid().ToString("N"));
            string portableRoot = Path.Combine(pathRoot, "portable-tool");
            string gameRoot = Path.Combine(pathRoot, "Quake II");
            string gameQ2ProX = Path.Combine(gameRoot, "baseq2", "q2pro-x");
            Directory.CreateDirectory(portableRoot);
            Directory.CreateDirectory(gameQ2ProX);
            try {
                Assert(GameLocation.Resolve(portableRoot, "") == Path.GetFullPath(portableRoot),
                       "blank GamePath searches from the folder containing the EXE");
                Assert(GameLocation.Resolve(portableRoot, gameRoot) == Path.GetFullPath(gameRoot),
                       "configured Quake II folder overrides the EXE location");
                Assert(GameLocation.Resolve(gameQ2ProX, "") ==
                       Path.GetFullPath(Path.Combine(gameRoot, "baseq2")),
                       "default q2pro-x placement also reaches the neighboring baseq2 menus");

                AppConfig pathConfig = AppConfig.Defaults();
                pathConfig.Settings.GamePath = gameRoot;
                IniStore.SaveConfig(Path.Combine(portableRoot, IniStore.FileName), pathConfig);
                using (MainForm movedTool = new MainForm(portableRoot, portableRoot)) {
                    Assert(movedTool.SelfTestSearchRoot == Path.GetFullPath(gameRoot),
                           "saved Quake II folder remains active when the utility is elsewhere");
                    Assert(!movedTool.SelfTestSetGamePath(Path.Combine(pathRoot, "missing")),
                           "a missing game folder is rejected");
                    Assert(IniStore.LoadConfig(Path.Combine(portableRoot, IniStore.FileName))
                               .Settings.GamePath == gameRoot,
                           "a rejected folder does not overwrite the saved working path");
                    movedTool.SelfTestUseExeFolder();
                    Assert(movedTool.SelfTestSearchRoot == Path.GetFullPath(portableRoot),
                           "Use EXE folder restores portable default resolution");
                }
                Assert(IniStore.LoadConfig(Path.Combine(portableRoot, IniStore.FileName))
                           .Settings.GamePath == "",
                       "portable default is stored as a blank GamePath in the shared INI");
            } finally {
                try { Directory.Delete(pathRoot, true); } catch { }
            }

            string firstRunRoot = Path.Combine(Path.GetTempPath(),
                "q2prox-weapon-menu-first-run-" + Guid.NewGuid().ToString("N"));
            Directory.CreateDirectory(firstRunRoot);
            try {
                using (MainForm firstRun = new MainForm(firstRunRoot, firstRunRoot)) { }
                string firstRunIni = Path.Combine(firstRunRoot, IniStore.FileName);
                Assert(File.Exists(firstRunIni),
                       "first UI launch creates the persistent INI beside the EXE");
                Assert(IniStore.Load(firstRunIni)["Chaingun"].Ru == "Чейнган",
                       "first-launch INI contains the built-in defaults");
                Dictionary<string, WeaponNames> saved = IniStore.Load(firstRunIni);
                saved["Chaingun"] = new WeaponNames { Ru = "Тестерган", En = "Tester Gun" };
                IniStore.Save(firstRunIni, saved);
                string savedHash = RenamerEngine.Hash(File.ReadAllBytes(firstRunIni));
                using (MainForm laterRun = new MainForm(firstRunRoot, firstRunRoot)) { }
                Assert(RenamerEngine.Hash(File.ReadAllBytes(firstRunIni)) == savedHash,
                       "later UI launch does not rewrite an existing user INI");
                Assert(IniStore.Load(firstRunIni)["Chaingun"].Ru == "Тестерган",
                       "later UI launch keeps the saved user name");
            } finally {
                try { Directory.Delete(firstRunRoot, true); } catch { }
            }

            string root = Path.Combine(Path.GetTempPath(), "q2prox-weapon-menu-renamer-" + Guid.NewGuid().ToString("N"));
            Directory.CreateDirectory(root);
            try {
                string menu = Path.Combine(root, "q2pro-x.menu2");
                string legacy = Path.Combine(root, "q2pro.menu");
                string ruFile = Path.Combine(root, "q2pro-x.menu.ru");
                string nestedDir = Path.Combine(root, "mod", "q2pro-x");
                Directory.CreateDirectory(nestedDir);
                string mp = Path.Combine(nestedDir, "q2pro-x-mp.menu2");

                string menuText =
                    "toggle --status \"Chaingun description stays\" --status-ru \"Описание чейнгана остаётся\" --name-ru \"Чейнган\" --items-ru \"Нет|Да\" \"Chaingun\" cl_predict_chaingun\r\n" +
                    "bind --name-ru \"Пулемёт\" \"Machinegun\" \"use Machinegun\"\r\n" +
                    "section --name-ru \"Рейлган\" \"Railgun\"\r\n";
                File.WriteAllText(menu, menuText, new UTF8Encoding(false));
                File.WriteAllText(legacy, "bind \"chaingun\" \"use Chaingun\"\r\n", Encoding.ASCII);
                File.WriteAllText(ruFile,
                    "item-ru \"chaingun\" \"Чейнган\"\r\nitems-ru \"Chaingun\" \"Нет|Да\"\r\n",
                    new UTF8Encoding(false));
                File.WriteAllText(mp, "range --name-ru \"Чейнган, с\" \"Chaingun, s\" cl_it_cg_s 0 300 5\n",
                                  new UTF8Encoding(false));

                Dictionary<string, WeaponNames> names = Weapons.Defaults();
                // Deliberately use Machinegun's default RU name for Chaingun: the
                // replacement must be single-pass and must not cascade into another weapon.
                names["Chaingun"] = new WeaponNames { Ru = "Пулемёт", En = "Tester Gun" };
                string ini = Path.Combine(root, IniStore.FileName);
                string state = Path.Combine(root, StateStore.FileName);
                IniStore.Save(ini, names);
                Dictionary<string, WeaponNames> roundTrip = IniStore.Load(ini);
                Assert(roundTrip["Chaingun"].Ru == "Пулемёт", "INI UTF-8 round-trip");

                Dictionary<string, string> originals = RenamerEngine.FindMenus(root)
                    .ToDictionary(f => f, f => RenamerEngine.Hash(File.ReadAllBytes(f)), StringComparer.OrdinalIgnoreCase);
                OperationResult applied = RenamerEngine.Apply(root, state, names);
                Assert(applied.FoundFiles == 4, "all q2pro menu families discovered");
                Assert(applied.ChangedFiles == 4, "all menu files changed");
                string changedMenu = File.ReadAllText(menu, Encoding.UTF8);
                Assert(changedMenu.Contains("--name-ru \"Пулемёт\""), "RU visible name changed");
                Assert(changedMenu.Contains("\"Tester Gun\" cl_predict_chaingun"), "EN visible name changed");
                Assert(changedMenu.Contains("Tester Gun description stays"), "EN visible status changed");
                Assert(changedMenu.Contains("Описание пулемёта остаётся"), "RU status changed with genitive");
                Assert(changedMenu.Contains("\"use Machinegun\""), "use command untouched");
                string changedLegacy = File.ReadAllText(legacy, Encoding.ASCII);
                Assert(changedLegacy.Contains("bind \"tester gun\" \"use Chaingun\""), "legacy bind label only");
                string changedRu = File.ReadAllText(ruFile, Encoding.UTF8);
                Assert(changedRu.Contains("item-ru \"tester gun\" \"Пулемёт\""), "translation key and value changed");
                Assert(changedRu.Contains("items-ru \"Tester Gun\" \"Нет|Да\""), "translation items key changed only");
                Assert(File.ReadAllText(mp, Encoding.UTF8).Contains("\"Пулемёт, с\" \"Tester Gun, s\""),
                       "compound labels changed in nested menu");

                OperationResult restored = RenamerEngine.Restore(root, state);
                Assert(restored.RestoredFiles == 4, "all menu files restored");
                foreach (KeyValuePair<string, string> original in originals)
                    Assert(RenamerEngine.Hash(File.ReadAllBytes(original.Key)) == original.Value,
                           "byte-exact restore: " + Path.GetFileName(original.Key));
                Assert(IniStore.Load(ini)["Chaingun"].Ru == "Пулемёт",
                       "restore keeps saved INI names");

                // Simulate a new Q2PRO-X build replacing a menu after names were applied.
                RenamerEngine.Apply(root, state, names);
                string newBuild = menuText + "section \"New build marker\"\r\n";
                File.WriteAllText(menu, newBuild, new UTF8Encoding(false));
                RenamerEngine.Apply(root, state, names);
                Assert(File.ReadAllText(menu, Encoding.UTF8).Contains("New build marker"),
                       "new build content preserved while names re-applied");
                RenamerEngine.Restore(root, state);
                Assert(File.ReadAllText(menu, Encoding.UTF8) == newBuild,
                       "restore returns exact defaults of the new build");

                Console.WriteLine("SELF-TEST PASS (INI, 4 menu families, visible-text agreement, command isolation, exact restore, new-build reapply)");
            } finally {
                try { Directory.Delete(root, true); } catch { }
            }
        }

        internal static void RunRealMenuCopy(string sourceRoot)
        {
            sourceRoot = Path.GetFullPath(sourceRoot);
            List<string> sourceMenus = RenamerEngine.FindMenus(sourceRoot);
            Assert(sourceMenus.Count != 0, "real menu fixture contains q2pro menu files");

            string root = Path.Combine(Path.GetTempPath(), "q2prox-weapon-menu-real-" + Guid.NewGuid().ToString("N"));
            Directory.CreateDirectory(root);
            try {
                Dictionary<string, byte[]> originals =
                    new Dictionary<string, byte[]>(StringComparer.OrdinalIgnoreCase);
                foreach (string source in sourceMenus) {
                    string relative = RenamerEngine.RelativePath(sourceRoot, source);
                    string target = Path.Combine(root, relative);
                    Directory.CreateDirectory(Path.GetDirectoryName(target));
                    File.Copy(source, target, true);
                    File.SetAttributes(target, FileAttributes.Normal);
                    originals[target] = File.ReadAllBytes(target);
                }

                Dictionary<string, WeaponNames> names = Weapons.Defaults();
                names["Machinegun"] = new WeaponNames { Ru = "Автомат", En = "Machinegun" };
                string state = Path.Combine(root, StateStore.FileName);
                OperationResult applied = RenamerEngine.Apply(root, state, names);
                Assert(applied.FoundFiles == sourceMenus.Count, "all real menu fixtures discovered in the copy");
                Assert(applied.ChangedFiles != 0, "real menu fixtures contain replaceable weapon labels");

                bool sawAutomaticLabel = false;
                bool sawAutomaticGenitive = false;
                bool sawAutomaticStatus = false;
                bool sawBadSourceCorrection = false;
                bool keptChaingunPhrase = false;
                foreach (KeyValuePair<string, byte[]> original in originals) {
                    TextEncodingInfo beforeEncoding;
                    TextEncodingInfo afterEncoding;
                    string before = MenuTransformer.Decode(original.Value, out beforeEncoding);
                    string after = MenuTransformer.Decode(File.ReadAllBytes(original.Key), out afterEncoding);
                    Assert(Matches(before, @"(?i)(?<![A-Za-z0-9_])[A-Za-z][A-Za-z0-9_]*_[A-Za-z0-9_]+(?![A-Za-z0-9_])")
                               .SequenceEqual(Matches(after, @"(?i)(?<![A-Za-z0-9_])[A-Za-z][A-Za-z0-9_]*_[A-Za-z0-9_]+(?![A-Za-z0-9_])")),
                           "all cvar/identifier tokens untouched: " + Path.GetFileName(original.Key));
                    Assert(Matches(before, "\"(?:use|set|reset|toggle|bind|exec) [^\"]*\"")
                               .SequenceEqual(Matches(after, "\"(?:use|set|reset|toggle|bind|exec) [^\"]*\"")),
                           "all quoted executable strings untouched: " + Path.GetFileName(original.Key));
                    Assert(Count(before, "use Chaingun") == Count(after, "use Chaingun"),
                           "weapon commands untouched: " + Path.GetFileName(original.Key));
                    Assert(Count(before, "cl_predict_chaingun") == Count(after, "cl_predict_chaingun"),
                           "cvar names untouched: " + Path.GetFileName(original.Key));
                    Assert(Count(before, "use Machinegun") == Count(after, "use Machinegun"),
                           "Machinegun commands untouched: " + Path.GetFileName(original.Key));
                    Assert(Count(before, "cl_predict_machinegun") == Count(after, "cl_predict_machinegun"),
                           "Machinegun cvar names untouched: " + Path.GetFileName(original.Key));
                    if (after.Contains("--name-ru \"Автомат\"") ||
                        after.Contains("item-ru \"Machinegun\" \"Автомат\""))
                        sawAutomaticLabel = true;
                    if (after.Contains("--name-ru \"Предикт автомата\""))
                        sawAutomaticGenitive = true;
                    if (after.Contains("стрельбы автомата.") &&
                        after.Contains("подбираемый автомат."))
                        sawAutomaticStatus = true;
                    if (after.Contains("для автомата."))
                        sawBadSourceCorrection = true;
                    if (after.Contains("Цепной пулемёт"))
                        keptChaingunPhrase = true;
                    Assert(!after.Contains("Предикт Автомат"),
                           "broken nominative/title-case phrase absent: " + Path.GetFileName(original.Key));
                }
                Assert(sawAutomaticLabel, "Machinegun RU label changed from Пулемёт to Автомат");
                Assert(sawAutomaticGenitive, "real menus use Предикт автомата");
                Assert(sawAutomaticStatus, "real RU status/help text uses matching forms");
                Assert(sawBadSourceCorrection, "context corrects source phrase для Пулемёт -> для автомата");
                Assert(keptChaingunPhrase, "Chaingun's Цепной пулемёт phrase is not stolen by Machinegun");

                OperationResult restored = RenamerEngine.Restore(root, state);
                Assert(restored.SkippedFiles == 0, "real menu copy restore has no conflicts");
                foreach (KeyValuePair<string, byte[]> original in originals)
                    Assert(File.ReadAllBytes(original.Key).SequenceEqual(original.Value),
                           "real menu copy byte-exact restore: " + Path.GetFileName(original.Key));

                Dictionary<string, WeaponNames> allNames = Weapons.Defaults();
                allNames["Blaster"] = new WeaponNames { Ru = "Пистолет", En = "Sidearm" };
                allNames["Shotgun"] = new WeaponNames { Ru = "Помпа", En = "Boomstick" };
                allNames["SuperShotgun"] = new WeaponNames { Ru = "Двустволка", En = "Twin Boomstick" };
                allNames["Machinegun"] = new WeaponNames { Ru = "Автомат", En = "Automatic Rifle" };
                allNames["Chaingun"] = new WeaponNames { Ru = "Миниган", En = "Minigun" };
                allNames["HandGrenade"] = new WeaponNames { Ru = "Бомба", En = "Hand Bomb" };
                allNames["GrenadeLauncher"] = new WeaponNames { Ru = "Бомбомёт", En = "Bomb Launcher" };
                allNames["RocketLauncher"] = new WeaponNames { Ru = "Базука", En = "Bazooka" };
                allNames["HyperBlaster"] = new WeaponNames { Ru = "Плазмоган", En = "Plasma Gun" };
                allNames["Railgun"] = new WeaponNames { Ru = "Рельса", En = "Rail Rifle" };
                allNames["BFG10K"] = new WeaponNames { Ru = "Большая пушка", En = "Big Gun" };
                OperationResult allApplied = RenamerEngine.Apply(root, state, allNames);
                Assert(allApplied.ChangedFiles == sourceMenus.Count,
                       "RU+EN custom names reach every real menu file");
                string allCombined = String.Join("\n", originals.Keys.Select(p => {
                    TextEncodingInfo encoding;
                    return MenuTransformer.Decode(File.ReadAllBytes(p), out encoding);
                }).ToArray());
                foreach (WeaponDef weapon in Weapons.All) {
                    WeaponNames custom = allNames[weapon.Key];
                    bool hasRuForm = RussianMorphology.GenerateForms(custom.Ru)
                        .Any(form => allCombined.IndexOf(form.Key, StringComparison.OrdinalIgnoreCase) >= 0);
                    Assert(hasRuForm, "all-weapons RU coverage: " + weapon.Key + " -> " + custom.Ru);
                    Assert(allCombined.IndexOf(custom.En, StringComparison.OrdinalIgnoreCase) >= 0,
                           "all-weapons EN coverage: " + weapon.Key + " -> " + custom.En);
                }
                foreach (KeyValuePair<string, byte[]> original in originals) {
                    TextEncodingInfo beforeEncoding;
                    TextEncodingInfo afterEncoding;
                    string before = MenuTransformer.Decode(original.Value, out beforeEncoding);
                    string after = MenuTransformer.Decode(File.ReadAllBytes(original.Key), out afterEncoding);
                    Assert(Matches(before, @"(?i)(?<![A-Za-z0-9_])[A-Za-z][A-Za-z0-9_]*_[A-Za-z0-9_]+(?![A-Za-z0-9_])")
                               .SequenceEqual(Matches(after, @"(?i)(?<![A-Za-z0-9_])[A-Za-z][A-Za-z0-9_]*_[A-Za-z0-9_]+(?![A-Za-z0-9_])")),
                           "all-weapons cvar/identifier isolation: " + Path.GetFileName(original.Key));
                    List<string> beforeCommands = Matches(before, "\"(?:use|set|reset|toggle|bind|exec) [^\"]*\"");
                    List<string> afterCommands = Matches(after, "\"(?:use|set|reset|toggle|bind|exec) [^\"]*\"");
                    Assert(beforeCommands.SequenceEqual(afterCommands),
                           "all-weapons executable isolation: " + Path.GetFileName(original.Key) +
                           "; removed=" + (beforeCommands.Except(afterCommands).FirstOrDefault() ?? "<none>") +
                           "; added=" + (afterCommands.Except(beforeCommands).FirstOrDefault() ?? "<none>"));
                }
                OperationResult allRestored = RenamerEngine.Restore(root, state);
                Assert(allRestored.SkippedFiles == 0, "all-weapons restore has no conflicts");
                foreach (KeyValuePair<string, byte[]> original in originals)
                    Assert(File.ReadAllBytes(original.Key).SequenceEqual(original.Value),
                           "all-weapons byte-exact restore: " + Path.GetFileName(original.Key));

                Console.WriteLine("REAL-MENU SELF-TEST PASS (files: " + sourceMenus.Count +
                                  ", Machinegun-only changed: " + applied.ChangedFiles +
                                  ", all-weapons changed: " + allApplied.ChangedFiles + ")");
            } finally {
                try { Directory.Delete(root, true); } catch { }
            }
        }

        internal static void RunActiveCellEdit()
        {
            string root = Path.Combine(Path.GetTempPath(), "q2prox-weapon-menu-ui-" + Guid.NewGuid().ToString("N"));
            Directory.CreateDirectory(root);
            try {
                File.WriteAllText(Path.Combine(root, "q2pro-x.menu2"),
                    "bind --name-ru \"Пулемёт\" \"Machinegun\" \"use Machinegun\"\r\n",
                    new UTF8Encoding(false));
                using (MainForm form = new MainForm(root, root)) {
                    form.CreateControl();
                    Assert(form.SelfTestReadsActiveCellEdit("Автомат"),
                           "active grid edit is read by Apply");
                }
                Console.WriteLine("ACTIVE-CELL SELF-TEST PASS");
            } finally {
                try { Directory.Delete(root, true); } catch { }
            }
        }

        internal static void RunInstallCopy(string sourceStorageRoot)
        {
            sourceStorageRoot = Path.GetFullPath(sourceStorageRoot);
            DirectoryInfo sourceStorage = new DirectoryInfo(sourceStorageRoot);
            Assert(sourceStorage.Exists, "install-copy source storage exists");
            Assert(sourceStorage.Parent != null &&
                   sourceStorage.Name.Equals("q2pro-x", StringComparison.OrdinalIgnoreCase) &&
                   sourceStorage.Parent.Name.Equals("baseq2", StringComparison.OrdinalIgnoreCase),
                   "install-copy fixture is baseq2\\q2pro-x");
            string sourceSearchRoot = sourceStorage.Parent.FullName;
            string sourceIni = Path.Combine(sourceStorageRoot, IniStore.FileName);
            string sourceState = Path.Combine(sourceStorageRoot, StateStore.FileName);
            Assert(File.Exists(sourceIni), "install-copy INI exists");
            Assert(File.Exists(sourceState), "install-copy state exists");

            List<string> sourceMenus = RenamerEngine.FindMenus(sourceSearchRoot);
            Dictionary<string, string> sourceHashes = sourceMenus.ToDictionary(
                p => p, p => RenamerEngine.Hash(File.ReadAllBytes(p)), StringComparer.OrdinalIgnoreCase);
            string tempRoot = Path.Combine(Path.GetTempPath(),
                "q2prox-weapon-menu-install-copy-" + Guid.NewGuid().ToString("N"));
            string tempSearchRoot = Path.Combine(tempRoot, "baseq2");
            string tempStorageRoot = Path.Combine(tempSearchRoot, "q2pro-x");
            Directory.CreateDirectory(tempStorageRoot);
            try {
                foreach (string source in sourceMenus) {
                    string relative = RenamerEngine.RelativePath(sourceSearchRoot, source);
                    string target = Path.Combine(tempSearchRoot, relative);
                    Directory.CreateDirectory(Path.GetDirectoryName(target));
                    File.Copy(source, target, true);
                    File.SetAttributes(target, FileAttributes.Normal);
                }
                string tempIni = Path.Combine(tempStorageRoot, IniStore.FileName);
                string tempState = Path.Combine(tempStorageRoot, StateStore.FileName);
                File.Copy(sourceIni, tempIni, true);
                File.Copy(sourceState, tempState, true);
                File.SetAttributes(tempState, FileAttributes.Normal);

                Dictionary<string, WeaponNames> names = IniStore.Load(tempIni);
                names["Machinegun"] = new WeaponNames { Ru = "Автомат", En = names["Machinegun"].En };
                OperationResult prepared = RenamerEngine.Restore(tempSearchRoot, tempState);
                Assert(prepared.SkippedFiles == 0,
                       "install-copy can restore its copied state to the clean build baseline");
                OperationResult applied = RenamerEngine.Apply(tempSearchRoot, tempState, names);
                Assert(applied.ChangedFiles != 0, "v1.2 changes the copied v1.1 output");
                string combined = String.Join("\n", RenamerEngine.FindMenus(tempSearchRoot)
                    .Select(p => {
                        TextEncodingInfo encoding;
                        return MenuTransformer.Decode(File.ReadAllBytes(p), out encoding);
                    }).ToArray());
                Assert(combined.Contains("--name-ru \"Предикт автомата\""),
                       "actual v1.1 state recovers to Предикт автомата");
                Assert(!combined.Contains("Предикт Автомат"),
                       "actual v1.1 broken form is removed");
            } finally {
                try { Directory.Delete(tempRoot, true); } catch { }
            }
            foreach (KeyValuePair<string, string> source in sourceHashes)
                Assert(RenamerEngine.Hash(File.ReadAllBytes(source.Key)) == source.Value,
                       "source install untouched: " + Path.GetFileName(source.Key));
            Console.WriteLine("INSTALL-COPY SELF-TEST PASS (actual menu/state layout, Автомат grammar, source untouched)");
        }

        internal static void VerifyLiveInstall(string storageRoot)
        {
            storageRoot = Path.GetFullPath(storageRoot);
            DirectoryInfo storage = new DirectoryInfo(storageRoot);
            Assert(storage.Parent != null &&
                   storage.Name.Equals("q2pro-x", StringComparison.OrdinalIgnoreCase) &&
                   storage.Parent.Name.Equals("baseq2", StringComparison.OrdinalIgnoreCase),
                   "live-install fixture is baseq2\\q2pro-x");
            string searchRoot = storage.Parent.FullName;
            BaselineState state = StateStore.Load(Path.Combine(storageRoot, StateStore.FileName));
            int checkedFiles = 0;
            StringBuilder combined = new StringBuilder();
            foreach (string file in RenamerEngine.FindMenus(searchRoot)) {
                string relative = RenamerEngine.RelativePath(searchRoot, file);
                BaselineEntry entry;
                Assert(state.Entries.TryGetValue(relative, out entry),
                       "live-install state owns " + relative);
                byte[] currentBytes = File.ReadAllBytes(file);
                string currentHash = RenamerEngine.Hash(currentBytes);
                Assert(currentHash.Equals(entry.AppliedHash, StringComparison.OrdinalIgnoreCase),
                       "live-install current hash matches applied state: " + relative +
                       "; current=" + currentHash + "; applied=" + entry.AppliedHash +
                       "; original=" + entry.OriginalHash);
                TextEncodingInfo originalEncoding;
                TextEncodingInfo currentEncoding;
                string original = MenuTransformer.Decode(entry.OriginalBytes, out originalEncoding);
                string current = MenuTransformer.Decode(currentBytes, out currentEncoding);
                Assert(Matches(original, @"(?i)(?<![A-Za-z0-9_])[A-Za-z][A-Za-z0-9_]*_[A-Za-z0-9_]+(?![A-Za-z0-9_])")
                           .SequenceEqual(Matches(current, @"(?i)(?<![A-Za-z0-9_])[A-Za-z][A-Za-z0-9_]*_[A-Za-z0-9_]+(?![A-Za-z0-9_])")),
                       "live-install all cvar/identifier tokens untouched: " + relative);
                Assert(Matches(original, "\"(?:use|set|reset|toggle|bind|exec) [^\"]*\"")
                           .SequenceEqual(Matches(current, "\"(?:use|set|reset|toggle|bind|exec) [^\"]*\"")),
                       "live-install all executable strings untouched: " + relative);
                combined.Append(current).Append('\n');
                checkedFiles++;
            }
            Assert(checkedFiles != 0, "live-install contains menu files");
            string all = combined.ToString();
            Assert(all.Contains("--name-ru \"Предикт автомата\""),
                   "live-install contains Предикт автомата");
            Assert(all.Contains("стрельбы автомата."),
                   "live-install status contains стрельбы автомата");
            Assert(!all.Contains("Предикт Автомат"),
                   "live-install contains no broken Предикт Автомат");
            Console.WriteLine("LIVE-INSTALL SELF-TEST PASS (files=" + checkedFiles +
                              ", grammar and exact command/cvar isolation)");
        }

        internal static void RunRussianGrammar()
        {
            string input =
                "toggle --status-ru \"Предсказывает локальный отклик стрельбы пулемёта.\" --name-ru \"Предикт пулемёта\" --items-ru \"Нет|Да\" \"Predict machinegun\" cl_predict_machinegun\r\n" +
                "toggle --status-ru \"Подсвечивать подбираемый пулемёт.\" --name-ru \"Пулемёт\" --items-ru \"Нет|Да\" \"Machinegun\" cl_vis_weapon_machinegun\r\n" +
                "blank --name-ru \"Подойти к пулемёту\" \"x\"\r\n" +
                "blank --name-ru \"Попадание пулемётом\" \"x\"\r\n" +
                "blank --name-ru \"Говорить о пулемёте\" \"x\"\r\n" +
                "blank --name-ru \"ПУЛЕМЁТ\" \"x\"\r\n" +
                "bind --status-ru \"Выбрать Пулемёт (use Machinegun).\" --name-ru \"Пулемёт\" \"Machinegun\" \"use Machinegun\"\r\n" +
                "bind --status-ru \"Выбрать ручные гранаты.\" --name-ru \"Гранаты\" \"Grenades\" \"use Grenades\"\r\n" +
                "blank --name-ru \"Урон ручных гранат\" \"x\"\r\n";
            Dictionary<string, WeaponNames> names = Weapons.Defaults();
            names["Machinegun"] = new WeaponNames { Ru = "Автомат", En = "Machinegun" };
            names["HandGrenade"] = new WeaponNames { Ru = "Бомба", En = "Hand Grenade" };
            int replacements;
            string output = MenuTransformer.Transform(input, names, out replacements);
            Assert(output.Contains("--name-ru \"Предикт автомата\""),
                   "genitive and lowercase: Предикт пулемёта -> Предикт автомата");
            Assert(output.Contains("стрельбы автомата."), "RU status description uses genitive");
            Assert(output.Contains("подбираемый автомат."), "accusative and lowercase in RU status");
            Assert(output.Contains("к автомату"), "dative after к");
            Assert(output.Contains("автоматом"), "instrumental");
            Assert(output.Contains("об автомате"), "prepositional and о/об agreement");
            Assert(output.Contains("--name-ru \"АВТОМАТ\""), "all-caps source stays all-caps");
            Assert(output.Contains("(use Machinegun)"), "documented executable command stays exact");
            Assert(output.Contains("\"use Machinegun\""), "real executable command stays exact");
            Assert(!output.Contains("Предикт Автомат"), "broken nominative/title-case form is absent");
            Assert(output.Contains("--name-ru \"Бомбы\""), "plural menu name preserved");
            Assert(output.Contains("Выбрать бомбы."), "plural accusative in status");
            Assert(output.Contains("Урон бомб"), "plural genitive for a custom feminine noun");
            Assert(output.Contains("\"use Grenades\""), "Grenades command stays exact");

            Dictionary<string, WeaponNames> multiword = Weapons.Defaults();
            multiword["Machinegun"] = new WeaponNames { Ru = "Штурмовая винтовка", En = "Machinegun" };
            string multiwordOutput = MenuTransformer.Transform(input, multiword, out replacements);
            Assert(multiwordOutput.Contains("Предикт штурмовой винтовки"),
                   "multiword adjective+noun genitive agreement");
            Assert(multiwordOutput.Contains("к штурмовой винтовке"),
                   "multiword dative agreement");
            Assert(multiwordOutput.Contains("штурмовой винтовкой"),
                   "multiword instrumental agreement");
            Assert(multiwordOutput.Contains("--name-ru \"ШТУРМОВАЯ ВИНТОВКА\""),
                   "multiword all-caps agreement");

            Assert(RussianMorphology.InflectPhrase("Мини-пушка", RuCase.Genitive, RuNumber.Singular) == "мини-пушки",
                   "hyphenated feminine genitive");
            Assert(RussianMorphology.InflectPhrase("Мини-пушка", RuCase.Instrumental, RuNumber.Singular) == "мини-пушкой",
                   "hyphenated feminine instrumental");
            Assert(RussianMorphology.InflectPhrase("Лазерный карабин", RuCase.Instrumental, RuNumber.Singular) == "лазерным карабином",
                   "masculine adjective+noun instrumental");
            Assert(RussianMorphology.InflectPhrase("Оружие", RuCase.Prepositional, RuNumber.Singular) == "оружии",
                   "irregular -ие prepositional");
            Assert(RussianMorphology.InflectPhrase("Узи", RuCase.Genitive, RuNumber.Singular) == "Узи",
                   "indeclinable Cyrillic name");
            Assert(RussianMorphology.InflectPhrase("РПГ", RuCase.Instrumental, RuNumber.Singular) == "РПГ",
                   "Cyrillic acronym remains indeclinable");

            string recoveryRoot = Path.Combine(Path.GetTempPath(),
                "q2prox-weapon-menu-grammar-recovery-" + Guid.NewGuid().ToString("N"));
            Directory.CreateDirectory(recoveryRoot);
            try {
                string recoveryMenu = Path.Combine(recoveryRoot, "q2pro-x.menu2");
                byte[] originalBytes = new UTF8Encoding(false).GetBytes(
                    "toggle --name-ru \"Предикт пулемёта\" \"Predict machinegun\" cl_predict_machinegun\r\n");
                byte[] badV11Bytes = new UTF8Encoding(false).GetBytes(
                    "toggle --name-ru \"Предикт Автомат\" \"Predict machinegun\" cl_predict_machinegun\r\n");
                File.WriteAllBytes(recoveryMenu, badV11Bytes);
                BaselineState oldState = new BaselineState();
                oldState.Entries["q2pro-x.menu2"] = new BaselineEntry {
                    RelativePath = "q2pro-x.menu2",
                    OriginalBytes = originalBytes,
                    OriginalHash = RenamerEngine.Hash(originalBytes),
                    AppliedHash = RenamerEngine.Hash(badV11Bytes)
                };
                string recoveryState = Path.Combine(recoveryRoot, StateStore.FileName);
                StateStore.Save(recoveryState, oldState);
                RenamerEngine.Apply(recoveryRoot, recoveryState, names);
                Assert(File.ReadAllText(recoveryMenu, Encoding.UTF8).Contains("Предикт автомата"),
                       "v1.2 recovers from v1.1 bad output using the clean stored baseline");
            } finally {
                try { Directory.Delete(recoveryRoot, true); } catch { }
            }
            Console.WriteLine("RUSSIAN-GRAMMAR SELF-TEST PASS");
        }

        private static int Count(string value, string needle)
        {
            int count = 0;
            int position = 0;
            while ((position = value.IndexOf(needle, position, StringComparison.OrdinalIgnoreCase)) >= 0) {
                count++;
                position += needle.Length;
            }
            return count;
        }

        private static List<string> Matches(string value, string pattern)
        {
            return Regex.Matches(value, pattern, RegexOptions.CultureInvariant)
                .Cast<Match>().Select(m => m.Value).ToList();
        }

        private static void Assert(bool condition, string message)
        {
            if (!condition)
                throw new Exception("SELF-TEST FAIL: " + message);
        }
    }
#endif

    internal static class Program
    {
        [STAThread]
        private static int Main(string[] args)
        {
#if SELF_TEST
            bool commandLine = args.Length > 0;
#else
            bool commandLine = false;
#endif
            try {
#if SELF_TEST
                if (args.Length == 1 && args[0].Equals("--self-test", StringComparison.OrdinalIgnoreCase)) {
                    SelfTest.Run();
                    return 0;
                }
                if (args.Length == 2 && args[0].Equals("--self-test-copy", StringComparison.OrdinalIgnoreCase)) {
                    SelfTest.RunRealMenuCopy(args[1]);
                    return 0;
                }
                if (args.Length == 1 && args[0].Equals("--self-test-active-cell", StringComparison.OrdinalIgnoreCase)) {
                    Application.EnableVisualStyles();
                    Application.SetCompatibleTextRenderingDefault(false);
                    SelfTest.RunActiveCellEdit();
                    return 0;
                }
                if (args.Length == 1 && args[0].Equals("--self-test-russian-grammar", StringComparison.OrdinalIgnoreCase)) {
                    SelfTest.RunRussianGrammar();
                    return 0;
                }
                if (args.Length == 2 && args[0].Equals("--self-test-install-copy", StringComparison.OrdinalIgnoreCase)) {
                    SelfTest.RunInstallCopy(args[1]);
                    return 0;
                }
                if (args.Length == 2 && args[0].Equals("--self-test-install-live", StringComparison.OrdinalIgnoreCase)) {
                    SelfTest.VerifyLiveInstall(args[1]);
                    return 0;
                }
#endif
                string storageRoot = AppDomain.CurrentDomain.BaseDirectory.TrimEnd(Path.DirectorySeparatorChar,
                                                                                   Path.AltDirectorySeparatorChar);
                string root = GameLocation.Resolve(storageRoot, "");
#if SELF_TEST
                if (args.Length == 1 && args[0].Equals("--apply-saved", StringComparison.OrdinalIgnoreCase)) {
                    string iniPath = Path.Combine(storageRoot, IniStore.FileName);
                    if (!File.Exists(iniPath))
                        throw new FileNotFoundException("Не найден сохранённый INI.", iniPath);
                    AppConfig config = IniStore.LoadConfig(iniPath);
                    root = GameLocation.Resolve(storageRoot, config.Settings.GamePath);
                    OperationResult result = RenamerEngine.Apply(root,
                        Path.Combine(storageRoot, StateStore.FileName), config.Names,
                        new UiText(config.Settings.InterfaceLanguage));
                    Console.WriteLine("APPLY-SAVED PASS (files=" + result.FoundFiles +
                                      ", changed=" + result.ChangedFiles +
                                      ", replacements=" + result.Replacements + ")");
                    return 0;
                }
#endif
                Application.EnableVisualStyles();
                Application.SetCompatibleTextRenderingDefault(false);
                Application.Run(new MainForm(root, storageRoot));
                return 0;
            } catch (Exception ex) {
                if (commandLine || !Environment.UserInteractive)
                    Console.Error.WriteLine(ex.ToString());
                else
                    MessageBox.Show(ex.ToString(), "Q2PRO-X Weapon Menu Names", MessageBoxButtons.OK, MessageBoxIcon.Error);
                return 1;
            }
        }

    }
}
