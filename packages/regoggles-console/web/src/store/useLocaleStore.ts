import { create } from "zustand";
import {
  applyDocumentLocale,
  resolveLocale,
  type LocalePreference,
} from "../i18n";

const LOCALE_KEY = "regoggles.locale";

interface LocaleState {
  preference: LocalePreference;
  setPreference: (preference: LocalePreference) => void;
}

function readPreference(): LocalePreference {
  try {
    const saved = localStorage.getItem(LOCALE_KEY);
    if (saved === "system" || saved === "zh" || saved === "en") return saved;
  } catch {
    // Private mode can reject storage. The system language still applies.
  }
  return "system";
}

export const useLocaleStore = create<LocaleState>((set) => ({
  preference: readPreference(),
  setPreference: (preference) => {
    set({ preference });
    applyDocumentLocale(resolveLocale(preference));
    try {
      localStorage.setItem(LOCALE_KEY, preference);
    } catch {
      // Keep the choice for this visit.
    }
  },
}));

applyDocumentLocale(resolveLocale(readPreference()));
