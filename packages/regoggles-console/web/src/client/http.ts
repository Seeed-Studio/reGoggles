import { isBoardHost } from "../model/board";
import { authHeader, clearHostAuth } from "./session";

export class DeviceHttpError extends Error {
  constructor(
    readonly code: "unreachable" | "rejected" | "badBody" | "unauthorized" | "mustChange",
    readonly detail = "",
    readonly mustChangePassword = false,
  ) {
    super(code);
    this.name = "DeviceHttpError";
  }
}

export function pageIsLocal(): boolean {
  if (import.meta.env.DEV) return true;
  const name = location.hostname;
  return name === "localhost" || name === "127.0.0.1";
}

/** Media tags cannot set headers, so the dev proxy reads `board` from the query. */
export function boardUrl(host: string, path: string): string {
  if (!pageIsLocal()) return `http://${host}${path}`;
  const join = path.includes("?") ? "&" : "?";
  return `${path}${join}board=${encodeURIComponent(host)}`;
}

export async function boardFetch(
  host: string,
  path: string,
  init?: RequestInit,
): Promise<Response> {
  if (!isBoardHost(host)) throw new DeviceHttpError("unreachable", host);
  const headers = new Headers(init?.headers);
  const publicAuth = isPublicAuth(path, init);
  const stored = publicAuth ? null : authHeader(host);
  const usingStored = Boolean(stored) && !headers.has("authorization");
  if (usingStored && stored) headers.set("authorization", stored);
  if (pageIsLocal()) headers.set("x-board-host", host);
  let response: Response;
  try {
    response = await fetch(pageIsLocal() ? path : `http://${host}${path}`, {
      ...init,
      headers,
    });
  } catch {
    throw new DeviceHttpError("unreachable", host);
  }
  if (response.status === 502) throw new DeviceHttpError("unreachable", host);
  if (response.status === 401 || response.status === 403) {
    const body: unknown = await response.json().catch(() => null);
    const must =
      Boolean((body as { must_change_password?: unknown } | null)?.must_change_password);
    if (response.status === 401 && usingStored) clearHostAuth(host);
    const message =
      (typeof (body as { message?: unknown } | null)?.message === "string"
        ? (body as { message: string }).message
        : "") || host;
    throw new DeviceHttpError(must ? "mustChange" : "unauthorized", message, must);
  }
  return response;
}

function isPublicAuth(path: string, init?: RequestInit): boolean {
  if (path.startsWith("/v1/auth/login")) return true;
  if (!path.includes("/v1/call")) return false;
  const body = init?.body;
  if (typeof body !== "string") return false;
  try {
    const row = JSON.parse(body) as { method?: string };
    return row.method === "auth.login";
  } catch {
    return false;
  }
}
