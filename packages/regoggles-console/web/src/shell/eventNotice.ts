type EventNotice = { text: string; tone: "info" | "warn" };

const listeners = new Set<(notice: EventNotice) => void>();

/** Show the same toast the glasses events use. */
export function pushEventNotice(text: string, tone: EventNotice["tone"] = "info") {
  for (const listener of listeners) listener({ text, tone });
}

export function onEventNotice(listener: (notice: EventNotice) => void) {
  listeners.add(listener);
  return () => {
    listeners.delete(listener);
  };
}
