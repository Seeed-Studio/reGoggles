import { en } from "./en";
import { zh, type Messages } from "./zh";

export type LocalePreference = "system" | "zh" | "en";
export type Locale = "zh" | "en";

const catalogs: Record<Locale, Messages> = { zh, en };

export function resolveLocale(preference: LocalePreference): Locale {
  if (preference === "zh" || preference === "en") return preference;
  const code = navigator.language.toLowerCase();
  if (code.startsWith("en")) return "en";
  if (code.startsWith("zh")) return "zh";
  return "zh";
}

export function messagesFor(locale: Locale): Messages {
  return catalogs[locale];
}

export function applyDocumentLocale(locale: Locale) {
  document.documentElement.lang = locale === "zh" ? "zh-CN" : "en";
}
