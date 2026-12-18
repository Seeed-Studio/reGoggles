const AUTH_KEY = "regoggles.deviceAuth";

export interface DeviceCreds {
  username: string;
  token: string;
}

let sessions: Record<string, DeviceCreds> = readSessions();
const listeners = new Set<() => void>();

function readSessions(): Record<string, DeviceCreds> {
  try {
    const raw = sessionStorage.getItem(AUTH_KEY);
    if (!raw) return {};
    const parsed: unknown = JSON.parse(raw);
    if (!parsed || typeof parsed !== "object") return {};
    return Object.fromEntries(
      Object.entries(parsed as Record<string, unknown>).flatMap(([host, value]) => {
        if (!value || typeof value !== "object") return [];
        const row = value as Record<string, unknown>;
        if (typeof row.username !== "string" || typeof row.token !== "string") return [];
        if (!row.token) return [];
        return [[host, { username: row.username, token: row.token }]];
      }),
    );
  } catch {
    return {};
  }
}

function emit() {
  try {
    sessionStorage.setItem(AUTH_KEY, JSON.stringify(sessions));
  } catch {
    // Private mode can reject storage; keep the session in memory.
  }
  listeners.forEach((listener) => listener());
}

export function subscribeAuth(listener: () => void): () => void {
  listeners.add(listener);
  return () => {
    listeners.delete(listener);
  };
}

export function authSessions(): Record<string, DeviceCreds> {
  return sessions;
}

export function isHostAuthed(host: string): boolean {
  return Boolean(sessions[host]?.token);
}

export function authHeader(host: string): string | null {
  const creds = sessions[host];
  return creds?.token ? `Bearer ${creds.token}` : null;
}

export function setHostAuth(host: string, username: string, token: string) {
  sessions = { ...sessions, [host]: { username, token } };
  emit();
}

export function clearHostAuth(host: string) {
  if (!sessions[host]) return;
  const next = { ...sessions };
  delete next[host];
  sessions = next;
  emit();
}

const PASS_KEY = "regoggles.devicePasswords";

function readPasswords(): Record<string, string> {
  try {
    const raw = localStorage.getItem(PASS_KEY);
    if (!raw) return {};
    const parsed: unknown = JSON.parse(raw);
    if (!parsed || typeof parsed !== "object") return {};
    return Object.fromEntries(
      Object.entries(parsed as Record<string, unknown>).flatMap(([host, value]) =>
        typeof value === "string" && value ? [[host, value]] : [],
      ),
    );
  } catch {
    return {};
  }
}

export function hostPassword(host: string): string | null {
  return readPasswords()[host] ?? null;
}

export function setHostPassword(host: string, password: string) {
  const next = { ...readPasswords(), [host]: password };
  try {
    localStorage.setItem(PASS_KEY, JSON.stringify(next));
  } catch {
    // Private mode can reject storage.
  }
}

export function clearHostPassword(host: string) {
  const next = { ...readPasswords() };
  delete next[host];
  try {
    localStorage.setItem(PASS_KEY, JSON.stringify(next));
  } catch {
    // Private mode can reject storage.
  }
}
