// SPDX-License-Identifier: GPL-3.0-only
using System.Globalization;

namespace F2FSwin
{
    static class Text
    {
        public const string Home = "https://github.com/backryun/F2FSwin";
        static readonly bool Korean = CultureInfo.CurrentUICulture.TwoLetterISOLanguageName == "ko";
        public static string Get(string english, string korean) { return Korean ? korean : english; }
    }
}
