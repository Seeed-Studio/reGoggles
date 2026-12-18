import { useEffect, useRef, useState, type ClipboardEvent, type KeyboardEvent } from "react";
import { terminalUrl } from "../client/device";
import { authHeader } from "../client/session";
import { useI18n } from "../i18n/useI18n";
import { useBoardStore } from "../store/useBoardStore";
import { useDeviceAuthStore } from "../store/useDeviceAuthStore";
import { PageFrame } from "./PageFrame";

interface Screen {
  rows: string[];
  col: number;
}

const EMPTY: Screen = { rows: [""], col: 0 };

function b64utf8(text: string): string {
  const bytes = new TextEncoder().encode(text);
  let binary = "";
  for (const byte of bytes) binary += String.fromCharCode(byte);
  return btoa(binary);
}

function utf8FromB64(data: string): string {
  const binary = atob(data);
  const bytes = new Uint8Array(binary.length);
  for (let i = 0; i < binary.length; i++) bytes[i] = binary.charCodeAt(i);
  return new TextDecoder().decode(bytes);
}

/** Keep a shell usable: carriage return, backspace, and erase-to-end. */
function applyPty(screen: Screen, chunk: string): Screen {
  const rows = screen.rows.length > 0 ? screen.rows.slice() : [""];
  let col = screen.col;
  const last = () => rows.length - 1;
  for (let i = 0; i < chunk.length; i++) {
    const ch = chunk[i];
    if (ch === "\n") {
      rows.push("");
      col = 0;
      continue;
    }
    if (ch === "\r") {
      col = 0;
      continue;
    }
    if (ch === "\b") {
      col = Math.max(0, col - 1);
      continue;
    }
    if (ch === "\u0007") continue;
    if (ch === "\u001b" && chunk[i + 1] === "[") {
      i += 2;
      let cmd = "";
      while (i < chunk.length && !/[A-Za-z]/.test(chunk[i])) i += 1;
      cmd = chunk[i] ?? "";
      if (cmd === "K") rows[last()] = (rows[last()] ?? "").slice(0, col);
      continue;
    }
    if (ch === "\u001b") {
      i += 1;
      continue;
    }
    if (ch < " " && ch !== "\t") continue;
    const glyph = ch === "\t" ? "  " : ch;
    const row = rows[last()] ?? "";
    rows[last()] = row.slice(0, col) + glyph + row.slice(col + glyph.length);
    col += glyph.length;
  }
  const capped = rows.length > 2000 ? rows.slice(rows.length - 2000) : rows;
  const keptCol = rows.length > 2000 && capped.length !== rows.length ? capped[capped.length - 1]?.length ?? 0 : col;
  return { rows: capped, col: keptCol };
}

function keyToBytes(event: KeyboardEvent<HTMLElement>): string | null {
  if (event.metaKey || event.altKey) return null;
  if (event.ctrlKey || event.metaKey) {
    if (event.key.length === 1) {
      const code = event.key.toLowerCase().charCodeAt(0);
      if (code >= 97 && code <= 122) return String.fromCharCode(code - 96);
    }
    return null;
  }
  switch (event.key) {
    case "Enter":
      return "\r";
    case "Backspace":
      return "\x7f";
    case "Tab":
      return "\t";
    case "Escape":
      return "\x1b";
    case "ArrowUp":
      return "\x1b[A";
    case "ArrowDown":
      return "\x1b[B";
    case "ArrowRight":
      return "\x1b[C";
    case "ArrowLeft":
      return "\x1b[D";
    case "Delete":
      return "\x1b[3~";
    case "Home":
      return "\x1b[H";
    case "End":
      return "\x1b[F";
    default:
      return event.key.length === 1 ? event.key : null;
  }
}

function measure(node: HTMLElement): { cols: number; rows: number } {
  const style = getComputedStyle(node);
  const canvas = document.createElement("canvas");
  const ctx = canvas.getContext("2d");
  const font = `${style.fontWeight} ${style.fontSize} ${style.fontFamily}`;
  let width = 8;
  if (ctx) {
    ctx.font = font;
    width = ctx.measureText("M").width || 8;
  }
  const line = Number.parseFloat(style.lineHeight) || 18;
  return {
    cols: Math.max(20, Math.floor(node.clientWidth / (width || 8))),
    rows: Math.max(8, Math.floor(node.clientHeight / line)),
  };
}

export function TerminalPage() {
  const { t } = useI18n();
  const host = useBoardStore((state) => state.host);
  const facts = useBoardStore((state) => state.facts);
  const link = useBoardStore((state) => state.link);
  const authed = useDeviceAuthStore((state) => state.isAuthed(host));
  const [screen, setScreen] = useState<Screen>(EMPTY);
  const [socketReady, setSocketReady] = useState(false);
  const screenRef = useRef<HTMLPreElement>(null);
  const paneRef = useRef<HTMLDivElement>(null);
  const socketRef = useRef<WebSocket | null>(null);
  const name = facts?.displayName || "reGoggles";
  const connected = link === "up" && socketReady;

  const writeOut = (chunk: string) => {
    if (!chunk) return;
    setScreen((current) => applyPty(current, chunk));
    window.requestAnimationFrame(() => {
      const node = screenRef.current;
      if (node) node.scrollTop = node.scrollHeight;
    });
  };

  const sendBytes = (text: string) => {
    const socket = socketRef.current;
    if (!socket || socket.readyState !== WebSocket.OPEN) {
      writeOut(`\n${t.terminal.disconnected}\n`);
      return;
    }
    socket.send(JSON.stringify({ a: "in", d: b64utf8(text) }));
  };

  useEffect(() => {
    socketRef.current?.close();
    socketRef.current = null;
    setSocketReady(false);
    setScreen(EMPTY);
    if (!authed) return;
    const header = authHeader(host);
    const token = header?.startsWith("Bearer ") ? header.slice(7) : "";
    if (!token) return;
    let opened = false;
    let exited = false;
    let cancelled = false;
    const socket = new WebSocket(terminalUrl(host, token));
    socket.binaryType = "arraybuffer";
    const resize = () => {
      const node = screenRef.current;
      if (!node || socket.readyState !== WebSocket.OPEN) return;
      const box = measure(node);
      socket.send(JSON.stringify({ a: "resize", cols: box.cols, rows: box.rows }));
    };
    socket.onopen = () => {
      if (cancelled) {
        socket.close();
        return;
      }
      opened = true;
      setSocketReady(true);
      resize();
      paneRef.current?.focus();
    };
    socket.onmessage = (event) => {
      const raw =
        typeof event.data === "string"
          ? event.data
          : new TextDecoder().decode(event.data as ArrayBuffer);
      if (!raw) return;
      let msg: { a?: string; d?: string; code?: number };
      try {
        msg = JSON.parse(raw) as { a?: string; d?: string; code?: number };
      } catch {
        writeOut(raw);
        return;
      }
      if (msg.a === "out" && typeof msg.d === "string") {
        writeOut(utf8FromB64(msg.d));
        return;
      }
      if (msg.a === "exit") {
        exited = true;
        setSocketReady(false);
        writeOut(`\n${t.terminal.ended(typeof msg.code === "number" ? msg.code : 0)}\n`);
      }
    };
    socket.onclose = () => {
      setSocketReady(false);
      if (cancelled || exited) return;
      writeOut(opened ? `\n${t.terminal.disconnected}\n` : `${t.errors.unreachable(host)}\n`);
    };
    socketRef.current = socket;
    const node = screenRef.current;
    const observer = node ? new ResizeObserver(() => resize()) : null;
    if (node) observer?.observe(node);
    return () => {
      cancelled = true;
      observer?.disconnect();
      socket.close();
      socketRef.current = null;
    };
  }, [host, authed, t]);

  const onKeyDown = (event: KeyboardEvent<HTMLDivElement>) => {
    const bytes = keyToBytes(event);
    if (!bytes) return;
    event.preventDefault();
    sendBytes(bytes);
  };

  const onPaste = (event: ClipboardEvent<HTMLDivElement>) => {
    const text = event.clipboardData.getData("text");
    if (!text) return;
    event.preventDefault();
    sendBytes(text.replace(/\r?\n/g, "\r"));
  };

  const rows = screen.rows;
  const last = rows[rows.length - 1] ?? "";
  const head = rows.slice(0, -1).join("\n");
  const left = last.slice(0, screen.col);
  const right = last.slice(screen.col);

  return (
    <PageFrame chrome={false}>
      <p className="terminal-note">{t.terminal.note}</p>
      <div
        className="mac-term device-terminal-shell"
        ref={paneRef}
        tabIndex={0}
        role="textbox"
        aria-label={t.terminal.title}
        aria-multiline="true"
        onKeyDown={onKeyDown}
        onPaste={onPaste}
        onMouseDown={() => paneRef.current?.focus()}
      >
        <div className="mac-term-bar device-terminal-bar">
          <span className="mac-term-lights" aria-hidden="true">
            <i />
            <i />
            <i />
          </span>
          <span className="mac-term-title">
            {name} — {host}
          </span>
          <span className={connected ? "mac-term-state on" : "mac-term-state"}>
            {connected ? t.terminal.connected : t.terminal.disconnected}
          </span>
        </div>
        <pre className="mac-term-screen device-terminal-output" ref={screenRef}>
          {head}
          {head ? "\n" : ""}
          {left}
          <span className="mac-term-cursor" />
          {right}
        </pre>
      </div>
    </PageFrame>
  );
}
