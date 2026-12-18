import { useEffect, useState } from "react";

export function clockLabel(seconds: number): string {
  const minutes = String(Math.floor(seconds / 60)).padStart(2, "0");
  const rest = String(seconds % 60).padStart(2, "0");
  return `${minutes}:${rest}`;
}

export function elapsedSeconds(startedAt: number | null, now = Date.now()): number {
  if (startedAt == null) return 0;
  return Math.max(0, Math.floor((now - startedAt) / 1000));
}

/** Shared wall-clock elapsed time so REC and the dock stay on the same second. */
export function useElapsedSeconds(startedAt: number | null): number {
  const [seconds, setSeconds] = useState(() => elapsedSeconds(startedAt));
  useEffect(() => {
    if (startedAt == null) {
      setSeconds(0);
      return;
    }
    const tick = () => setSeconds(elapsedSeconds(startedAt));
    tick();
    const timer = window.setInterval(tick, 200);
    return () => window.clearInterval(timer);
  }, [startedAt]);
  return startedAt == null ? 0 : seconds;
}
