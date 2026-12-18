import { useEffect, useState, type AnimationEvent } from "react";

export function EventToast({
  text,
  tone,
  closeLabel,
  onDone,
}: {
  text: string;
  tone: "info" | "warn";
  closeLabel: string;
  onDone: () => void;
}) {
  const [leaving, setLeaving] = useState(false);
  const [held, setHeld] = useState(false);

  useEffect(() => {
    if (held || leaving) return;
    const timer = window.setTimeout(() => setLeaving(true), tone === "warn" ? 10000 : 5000);
    return () => window.clearTimeout(timer);
  }, [held, leaving, tone]);

  const finish = (event: AnimationEvent<HTMLDivElement>) => {
    if (leaving && event.target === event.currentTarget) onDone();
  };

  return (
    <div
      className={`event-toast${tone === "warn" ? " is-warn" : ""}${leaving ? " is-leaving" : ""}`}
      role={tone === "warn" ? "alert" : "status"}
      aria-live={tone === "warn" ? "assertive" : "polite"}
      onMouseEnter={() => setHeld(true)}
      onMouseLeave={() => setHeld(false)}
      onAnimationEnd={finish}
    >
      <i aria-hidden="true" />
      <span>{text}</span>
      <button type="button" aria-label={closeLabel} onClick={() => setLeaving(true)}>
        <svg viewBox="0 0 24 24" aria-hidden="true">
          <path d="M6 6l12 12M18 6 6 18" />
        </svg>
      </button>
    </div>
  );
}
