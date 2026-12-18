import { messagesFor, resolveLocale } from ".";
import { useLocaleStore } from "../store/useLocaleStore";

export function useI18n() {
  const preference = useLocaleStore((state) => state.preference);
  const setPreference = useLocaleStore((state) => state.setPreference);
  const locale = resolveLocale(preference);
  return { t: messagesFor(locale), locale, preference, setPreference };
}
