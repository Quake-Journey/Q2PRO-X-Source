using System;
using System.Collections.Generic;
using System.Linq;
using System.Text;
using System.Text.RegularExpressions;

namespace Q2ProXWeaponMenuRenamer
{
    internal enum RuCase
    {
        Nominative = 0,
        Genitive = 1,
        Dative = 2,
        Accusative = 3,
        Instrumental = 4,
        Prepositional = 5
    }

    internal enum RuNumber
    {
        Singular = 0,
        Plural = 1
    }

    internal sealed class RuAnalysis
    {
        internal RuNumber Number;
        internal int CaseMask;
    }

    internal sealed class AliasMeaning
    {
        internal string WeaponKey;
        internal readonly List<RuAnalysis> Analyses = new List<RuAnalysis>();
    }

    internal static class RussianMorphology
    {
        internal const int AllCasesMask = (1 << 6) - 1;

        private static readonly Regex WordRegex =
            new Regex(@"[\p{L}\p{N}]+", RegexOptions.CultureInvariant);
        private static readonly Regex CyrillicRegex =
            new Regex(@"[А-Яа-яЁё]", RegexOptions.CultureInvariant);

        private static readonly Dictionary<string, string[]> Irregular =
            new Dictionary<string, string[]>(StringComparer.OrdinalIgnoreCase) {
                { "оружие", new string[] {
                    "оружие", "оружия", "оружию", "оружие", "оружием", "оружии",
                    "оружия", "оружий", "оружиям", "оружия", "оружиями", "оружиях" } },
                { "ружьё", new string[] {
                    "ружьё", "ружья", "ружью", "ружьё", "ружьём", "ружье",
                    "ружья", "ружей", "ружьям", "ружья", "ружьями", "ружьях" } },
                { "огонь", new string[] {
                    "огонь", "огня", "огню", "огонь", "огнём", "огне",
                    "огни", "огней", "огням", "огни", "огнями", "огнях" } },
                { "пламя", new string[] {
                    "пламя", "пламени", "пламени", "пламя", "пламенем", "пламени",
                    "пламена", "пламён", "пламенам", "пламена", "пламенами", "пламенах" } }
            };

        internal static IEnumerable<KeyValuePair<string, RuAnalysis>> GenerateForms(string lemma)
        {
            for (int number = 0; number < 2; number++) {
                for (int grammaticalCase = 0; grammaticalCase < 6; grammaticalCase++) {
                    RuNumber n = (RuNumber)number;
                    RuCase c = (RuCase)grammaticalCase;
                    yield return new KeyValuePair<string, RuAnalysis>(
                        InflectPhrase(lemma, c, n),
                        new RuAnalysis { Number = n, CaseMask = 1 << grammaticalCase });
                }
            }
        }

        internal static string InflectPhrase(string phrase, RuCase grammaticalCase, RuNumber number)
        {
            MatchCollection matches = WordRegex.Matches(phrase);
            int head = -1;
            for (int i = matches.Count - 1; i >= 0; i--) {
                if (ContainsCyrillic(matches[i].Value)) {
                    head = i;
                    break;
                }
            }
            if (head < 0)
                return phrase;

            StringBuilder result = new StringBuilder(phrase);
            for (int i = matches.Count - 1; i >= 0; i--) {
                Match match = matches[i];
                if (!ContainsCyrillic(match.Value))
                    continue;
                string changed;
                if (i == head)
                    changed = InflectNoun(match.Value, grammaticalCase, number);
                else if (LooksLikeAdjective(match.Value))
                    changed = InflectAdjective(match.Value, grammaticalCase, number);
                else
                    changed = match.Value.ToLowerInvariant();
                result.Remove(match.Index, match.Length);
                result.Insert(match.Index, changed);
            }
            return result.ToString();
        }

        internal static RuAnalysis ResolveAnalysis(string text, Match match, AliasMeaning meaning)
        {
            int unionMask = 0;
            foreach (RuAnalysis analysis in meaning.Analyses)
                unionMask |= analysis.CaseMask;
            RuCase grammaticalCase = ResolveCase(text, match, unionMask);
            int wanted = 1 << (int)grammaticalCase;
            RuAnalysis selected = meaning.Analyses.FirstOrDefault(a => (a.CaseMask & wanted) != 0);
            if (selected == null)
                selected = meaning.Analyses.Count == 0
                    ? new RuAnalysis { Number = RuNumber.Singular, CaseMask = wanted }
                    : meaning.Analyses[0];
            return new RuAnalysis { Number = selected.Number, CaseMask = wanted };
        }

        internal static RuCase ResolveCase(string text, Match match, int availableMask)
        {
            string prefix = text.Substring(0, match.Index);
            Match previous = Regex.Match(prefix,
                @"(?i)(?:^|[^\p{L}])([\p{L}ёЁ]+)\s*$",
                RegexOptions.CultureInvariant);
            if (previous.Success) {
                string word = previous.Groups[1].Value.ToLowerInvariant();
                if (In(word, "без", "для", "до", "из", "от", "у", "возле", "вокруг", "после", "кроме", "около"))
                    return RuCase.Genitive;
                if (In(word, "к"))
                    return RuCase.Dative;
                if (In(word, "с", "со", "над", "под", "перед", "между"))
                    return RuCase.Instrumental;
                if (In(word, "о", "об", "обо", "при"))
                    return RuCase.Prepositional;
                if (In(word, "про", "через"))
                    return RuCase.Accusative;
                if (In(word, "предикт", "прогноз", "интервал", "громкость", "цвет", "звук", "подсветка", "настройка", "настройки", "выстрел"))
                    return RuCase.Genitive;
                if (In(word, "выбрать", "показывать", "подсвечивать", "отслеживать", "включить", "использовать"))
                    return RuCase.Accusative;
            }

            RuCase only;
            if (TrySingleCase(availableMask, out only))
                return only;
            if ((availableMask & (1 << (int)RuCase.Nominative)) != 0)
                return RuCase.Nominative;
            for (int i = 0; i < 6; i++)
                if ((availableMask & (1 << i)) != 0)
                    return (RuCase)i;
            return RuCase.Nominative;
        }

        internal static string ApplySourceCasing(string source, string target, string text, int matchIndex)
        {
            List<char> letters = source.Where(Char.IsLetter).ToList();
            if (letters.Count == 0)
                return target;
            if (letters.All(Char.IsUpper))
                return target.ToUpperInvariant();
            if (letters.All(Char.IsLower))
                return LowercaseNatural(target);

            bool forceLower = false;
            string prefix = text.Substring(0, matchIndex);
            Match previous = Regex.Match(prefix,
                @"(?i)(?:^|[^\p{L}])([\p{L}ёЁ]+)\s*$",
                RegexOptions.CultureInvariant);
            if (previous.Success) {
                string word = previous.Groups[1].Value.ToLowerInvariant();
                forceLower = In(word, "без", "для", "до", "из", "от", "у", "возле", "вокруг", "после",
                    "кроме", "около", "к", "с", "со", "над", "под", "перед", "между", "о", "об", "обо",
                    "при", "про", "через", "предикт", "прогноз", "интервал", "громкость", "цвет", "звук",
                    "подсветка", "настройка", "настройки", "выстрел", "выбрать", "показывать", "подсвечивать",
                    "отслеживать", "включить", "использовать");
            }

            char firstSource = letters[0];
            if (forceLower || Char.IsLower(firstSource))
                return LowercaseNatural(target);
            return ChangeFirstLetter(target, true);
        }

        internal static string FixPrepositions(string value)
        {
            value = Regex.Replace(value, @"(?i)\bо\s+(?=[аеёиоуыэюя])", delegate(Match match) {
                return Char.IsUpper(match.Value[0]) ? "Об " : "об ";
            }, RegexOptions.CultureInvariant);
            value = Regex.Replace(value, @"(?i)\bоб\s+(?=[бвгджзйклмнпрстфхцчшщ])", delegate(Match match) {
                return Char.IsUpper(match.Value[0]) ? "О " : "о ";
            }, RegexOptions.CultureInvariant);
            return value;
        }

        internal static bool IsProtectedCommandOccurrence(string value, Match match)
        {
            string prefix = value.Substring(0, match.Index);
            return Regex.IsMatch(prefix, @"(?i)\b(?:use|set|reset|toggle|bind|exec)\s+$",
                                 RegexOptions.CultureInvariant);
        }

        private static string InflectNoun(string original, RuCase grammaticalCase, RuNumber number)
        {
            string word = original.ToLowerInvariant();
            List<char> originalLetters = original.Where(Char.IsLetter).ToList();
            if (original.Any(Char.IsDigit) ||
                (originalLetters.Count >= 2 && originalLetters.All(Char.IsUpper)) ||
                word.EndsWith("и") || word.EndsWith("ы") || word.EndsWith("у") ||
                word.EndsWith("ю") || word.EndsWith("э"))
                return original;
            string[] forms;
            if (Irregular.TryGetValue(word, out forms))
                return forms[(number == RuNumber.Plural ? 6 : 0) + (int)grammaticalCase];

            if (number == RuNumber.Plural)
                return InflectNounPlural(word, grammaticalCase);

            if (grammaticalCase == RuCase.Nominative || grammaticalCase == RuCase.Accusative)
                return word;
            if (word.EndsWith("ия")) {
                string stem = word.Substring(0, word.Length - 2);
                return Pick(grammaticalCase, word, stem + "ии", stem + "ии", word, stem + "ией", stem + "ии");
            }
            if (word.EndsWith("ие")) {
                string stem = word.Substring(0, word.Length - 2);
                return Pick(grammaticalCase, word, stem + "ия", stem + "ию", word, stem + "ием", stem + "ии");
            }
            if (word.EndsWith("ий")) {
                string stem = word.Substring(0, word.Length - 2);
                return Pick(grammaticalCase, word, stem + "ия", stem + "ию", word, stem + "ием", stem + "ии");
            }
            char last = word[word.Length - 1];
            string baseWord = word.Substring(0, word.Length - 1);
            if (last == 'а') {
                string gen = baseWord + (NeedsI(baseWord) ? "и" : "ы");
                return Pick(grammaticalCase, word, gen, baseWord + "е", baseWord + "у", baseWord + "ой", baseWord + "е");
            }
            if (last == 'я')
                return Pick(grammaticalCase, word, baseWord + "и", baseWord + "е", baseWord + "ю", baseWord + "ей", baseWord + "е");
            if (last == 'ь') {
                if (IsFeminineSoft(word))
                    return Pick(grammaticalCase, word, baseWord + "и", baseWord + "и", word, baseWord + "ью", baseWord + "и");
                return Pick(grammaticalCase, word, baseWord + "я", baseWord + "ю", word, baseWord + "ем", baseWord + "е");
            }
            if (last == 'й')
                return Pick(grammaticalCase, word, baseWord + "я", baseWord + "ю", word, baseWord + "ем", baseWord + "е");
            if (last == 'о')
                return Pick(grammaticalCase, word, baseWord + "а", baseWord + "у", word, baseWord + "ом", baseWord + "е");
            if (last == 'е' || last == 'ё')
                return Pick(grammaticalCase, word, baseWord + "я", baseWord + "ю", word, baseWord + "ем", baseWord + "е");
            return Pick(grammaticalCase, word, word + "а", word + "у", word, word + "ом", word + "е");
        }

        private static string InflectNounPlural(string word, RuCase grammaticalCase)
        {
            char last = word[word.Length - 1];
            string stem = word.Substring(0, word.Length - 1);
            string nominative;
            string genitive;
            string pluralStem;
            bool soft;

            if (last == 'а') {
                nominative = stem + (NeedsI(stem) ? "и" : "ы");
                genitive = stem;
                if (stem.EndsWith("к") && stem.Length >= 2) {
                    char beforeK = stem[stem.Length - 2];
                    genitive = stem.Substring(0, stem.Length - 1) +
                        ("жшчщй".IndexOf(beforeK) >= 0 ? "ек" : "ок");
                }
                pluralStem = stem;
                soft = false;
            } else if (last == 'я') {
                nominative = stem + "и";
                genitive = stem + "ь";
                pluralStem = stem;
                soft = true;
            } else if (last == 'й') {
                nominative = stem + "и";
                genitive = stem + "ев";
                pluralStem = stem;
                soft = true;
            } else if (last == 'ь') {
                nominative = stem + "и";
                genitive = stem + "ей";
                pluralStem = stem;
                soft = true;
            } else if (last == 'о') {
                nominative = stem + "а";
                genitive = stem;
                pluralStem = stem;
                soft = false;
            } else if (last == 'е' || last == 'ё') {
                nominative = stem + "я";
                genitive = stem + "й";
                pluralStem = stem;
                soft = true;
            } else {
                nominative = word + (NeedsI(word) ? "и" : "ы");
                genitive = word + "ов";
                pluralStem = word;
                soft = false;
            }

            if (grammaticalCase == RuCase.Nominative || grammaticalCase == RuCase.Accusative)
                return nominative;
            if (grammaticalCase == RuCase.Genitive)
                return genitive;
            if (grammaticalCase == RuCase.Dative)
                return pluralStem + (soft ? "ям" : "ам");
            if (grammaticalCase == RuCase.Instrumental)
                return pluralStem + (soft ? "ями" : "ами");
            return pluralStem + (soft ? "ях" : "ах");
        }

        private static string InflectAdjective(string original, RuCase grammaticalCase, RuNumber number)
        {
            string word = original.ToLowerInvariant();
            string stem;
            bool soft;
            if (word.EndsWith("ый") || word.EndsWith("ой") || word.EndsWith("ий")) {
                stem = word.Substring(0, word.Length - 2);
                soft = word.EndsWith("ий");
                if (number == RuNumber.Plural)
                    return AdjectivePlural(stem, soft, grammaticalCase);
                return Pick(grammaticalCase, word, stem + (soft ? "его" : "ого"),
                    stem + (soft ? "ему" : "ому"), word, stem + (soft ? "им" : "ым"),
                    stem + (soft ? "ем" : "ом"));
            }
            if (word.EndsWith("ая") || word.EndsWith("яя")) {
                stem = word.Substring(0, word.Length - 2);
                soft = word.EndsWith("яя");
                if (number == RuNumber.Plural)
                    return AdjectivePlural(stem, soft, grammaticalCase);
                string oblique = stem + (soft ? "ей" : "ой");
                return Pick(grammaticalCase, word, oblique, oblique,
                    stem + (soft ? "юю" : "ую"), oblique, oblique);
            }
            if (word.EndsWith("ое") || word.EndsWith("ее")) {
                stem = word.Substring(0, word.Length - 2);
                soft = word.EndsWith("ее");
                if (number == RuNumber.Plural)
                    return AdjectivePlural(stem, soft, grammaticalCase);
                return Pick(grammaticalCase, word, stem + (soft ? "его" : "ого"),
                    stem + (soft ? "ему" : "ому"), word, stem + (soft ? "им" : "ым"),
                    stem + (soft ? "ем" : "ом"));
            }
            if (word.EndsWith("ые") || word.EndsWith("ие")) {
                stem = word.Substring(0, word.Length - 2);
                soft = word.EndsWith("ие");
                return AdjectivePlural(stem, soft, grammaticalCase);
            }
            return word;
        }

        private static string AdjectivePlural(string stem, bool soft, RuCase grammaticalCase)
        {
            string nominative = stem + (soft ? "ие" : "ые");
            if (grammaticalCase == RuCase.Nominative || grammaticalCase == RuCase.Accusative)
                return nominative;
            if (grammaticalCase == RuCase.Genitive || grammaticalCase == RuCase.Prepositional)
                return stem + (soft ? "их" : "ых");
            if (grammaticalCase == RuCase.Dative)
                return stem + (soft ? "им" : "ым");
            return stem + (soft ? "ими" : "ыми");
        }

        private static string Pick(RuCase grammaticalCase, string nominative, string genitive,
                                   string dative, string accusative, string instrumental,
                                   string prepositional)
        {
            string[] values = new string[] { nominative, genitive, dative, accusative, instrumental, prepositional };
            return values[(int)grammaticalCase];
        }

        private static bool LooksLikeAdjective(string word)
        {
            string lower = word.ToLowerInvariant();
            return lower.EndsWith("ый") || lower.EndsWith("ой") || lower.EndsWith("ий") ||
                   lower.EndsWith("ая") || lower.EndsWith("яя") ||
                   lower.EndsWith("ое") || lower.EndsWith("ее") ||
                   lower.EndsWith("ые");
        }

        private static bool IsFeminineSoft(string word)
        {
            return word.EndsWith("дробь") || word.EndsWith("площадь") ||
                   word.EndsWith("мощь") || word.EndsWith("тень");
        }

        private static bool NeedsI(string stem)
        {
            if (String.IsNullOrEmpty(stem))
                return false;
            return "гкхжчшщц".IndexOf(stem[stem.Length - 1]) >= 0;
        }

        private static bool ContainsCyrillic(string value)
        {
            return CyrillicRegex.IsMatch(value);
        }

        private static bool TrySingleCase(int mask, out RuCase grammaticalCase)
        {
            grammaticalCase = RuCase.Nominative;
            if (mask == 0 || (mask & (mask - 1)) != 0)
                return false;
            for (int i = 0; i < 6; i++) {
                if ((mask & (1 << i)) != 0) {
                    grammaticalCase = (RuCase)i;
                    return true;
                }
            }
            return false;
        }

        private static bool In(string value, params string[] candidates)
        {
            return candidates.Contains(value, StringComparer.OrdinalIgnoreCase);
        }

        private static string ChangeFirstLetter(string value, bool upper)
        {
            for (int i = 0; i < value.Length; i++) {
                if (!Char.IsLetter(value[i]))
                    continue;
                string firstToken = Regex.Match(value.Substring(i), @"^[\p{L}\p{N}-]+").Value;
                if (!upper && firstToken.Any(Char.IsDigit) && firstToken.Where(Char.IsLetter).All(Char.IsUpper))
                    return value;
                char changed = upper ? Char.ToUpperInvariant(value[i]) : Char.ToLowerInvariant(value[i]);
                if (changed == value[i])
                    return value;
                return value.Substring(0, i) + changed + value.Substring(i + 1);
            }
            return value;
        }

        private static string LowercaseNatural(string value)
        {
            MatchCollection words = WordRegex.Matches(value);
            StringBuilder result = new StringBuilder(value);
            for (int i = words.Count - 1; i >= 0; i--) {
                Match word = words[i];
                List<char> letters = word.Value.Where(Char.IsLetter).ToList();
                bool acronym = letters.Count >= 2 && letters.All(Char.IsUpper) &&
                               (letters.Count <= 5 || word.Value.Any(Char.IsDigit));
                if (acronym)
                    continue;
                string lower = word.Value.ToLowerInvariant();
                result.Remove(word.Index, word.Length);
                result.Insert(word.Index, lower);
            }
            return result.ToString();
        }
    }
}
