import { useCallback, useEffect, useState } from "react";
import { noticeText } from "../i18n/text";
import { useI18n } from "../i18n/useI18n";

export function useNotice() {
  const { t } = useI18n();
  const [notice, setNotice] = useState<string | null>(null);
  const [tone, setTone] = useState<"info" | "warn">("info");
  const clear = useCallback(() => setNotice(null), []);
  const run = useCallback(
    async (action: () => Promise<string | void>) => {
      try {
        const message = await action();
        setTone("info");
        setNotice(message ?? null);
      } catch (error) {
        setTone("warn");
        setNotice(noticeText(t, error));
      }
    },
    [t],
  );
  useEffect(() => {
    if (!notice) return;
    const timer = window.setTimeout(() => setNotice(null), tone === "warn" ? 8000 : 4000);
    return () => window.clearTimeout(timer);
  }, [notice, tone]);
  return { notice, tone, run, clear };
}
