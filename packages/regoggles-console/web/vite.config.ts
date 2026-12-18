import http from "node:http";
import type { IncomingMessage } from "node:http";
import type { Duplex } from "node:stream";
import type { Connect, Plugin, PreviewServer, ViteDevServer } from "vite";
import react from "@vitejs/plugin-react";

const HOTSPOT_HOST = "192.168.9.1";

function boardHost(header: string | string[] | undefined): string {
  const value = Array.isArray(header) ? header[0] : header;
  if (value && /^(?:\d{1,3}\.){3}\d{1,3}$/.test(value)) return value;
  return HOTSPOT_HOST;
}

function hostOf(req: Connect.IncomingMessage): string {
  const raw = req.url ?? "";
  const query = raw.split("?")[1] ?? "";
  const board = new URLSearchParams(query).get("board");
  if (board && /^(?:\d{1,3}\.){3}\d{1,3}$/.test(board)) return board;
  return boardHost(req.headers["x-board-host"]);
}

function stripBoard(raw: string): string {
  const [path, query = ""] = raw.split("?");
  const params = new URLSearchParams(query);
  params.delete("board");
  params.delete("port");
  const rest = params.toString();
  return rest ? `${path}?${rest}` : path;
}

function offerPortOf(req: Connect.IncomingMessage): number {
  const raw = req.url ?? "";
  const query = raw.split("?")[1] ?? "";
  const fromQuery = Number(new URLSearchParams(query).get("port"));
  if (fromQuery === 8090 || fromQuery === 8091) return fromQuery;
  const header = req.headers["x-board-port"];
  const fromHeader = Number(Array.isArray(header) ? header[0] : header);
  if (fromHeader === 8090 || fromHeader === 8091) return fromHeader;
  return 8090;
}

function attachBoardProxy(middlewares: Connect.Server) {
  middlewares.use((req, res, next) => {
    const raw = req.url ?? "";
    const offer = raw === "/offer" || raw.startsWith("/offer?");
    const api = raw === "/v1" || raw.startsWith("/v1/") || raw.startsWith("/v1?");
    if (!offer && !api) {
      next();
      return;
    }
    if (String(req.headers.upgrade ?? "").toLowerCase() === "websocket") {
      next();
      return;
    }
    const host = hostOf(req);
    const method = req.method ?? "GET";
    const targetPath = stripBoard(raw);
    const port = offer ? offerPortOf(req) : 80;
    const headers: Record<string, string> = {
      host: offer ? `${host}:${port}` : host,
    };
    for (const name of [
      "authorization",
      "content-type",
      "content-length",
      "range",
      "accept",
    ]) {
      const value = req.headers[name];
      if (value) headers[name] = Array.isArray(value) ? value.join(", ") : value;
    }
    const proxyReq = http.request(
      {
        hostname: host,
        port,
        path: targetPath,
        method,
        headers,
      },
      (proxyRes) => {
        res.statusCode = proxyRes.statusCode ?? 502;
        for (const name of [
          "content-type",
          "content-range",
          "accept-ranges",
          "content-length",
          "content-disposition",
          "cache-control",
        ]) {
          const value = proxyRes.headers[name];
          if (!value) continue;
          res.setHeader(name, Array.isArray(value) ? value.join(", ") : value);
        }
        proxyRes.on("error", () => {
          if (!res.writableEnded) res.end();
        });
        proxyRes.pipe(res);
      },
    );
    proxyReq.setTimeout(0);
    proxyReq.on("error", () => {
      if (!res.headersSent) res.statusCode = 502;
      if (!res.writableEnded) res.end();
    });
    req.pipe(proxyReq);
  });
}

const wiredServers = new WeakSet<http.Server>();

function attachBoardWs(server?: http.Server | null) {
  if (!server || wiredServers.has(server)) return;
  wiredServers.add(server);
  server.on("upgrade", (req: IncomingMessage, socket: Duplex, head: Buffer) => {
    const raw = req.url ?? "";
    if (!raw.startsWith("/v1/term") && !raw.startsWith("/v1/events")) return;
    const host = hostOf(req);
    const proxy = http.request({
      hostname: host,
      port: 80,
      path: stripBoard(raw),
      method: "GET",
      headers: { ...req.headers, host },
    });
    socket.on("error", () => {
      proxy.destroy();
    });
    proxy.on("upgrade", (proxyRes, proxySocket, proxyHead) => {
      const lines = [`HTTP/1.1 ${proxyRes.statusCode ?? 101} Switching Protocols`];
      for (const [key, value] of Object.entries(proxyRes.headers)) {
        if (!value) continue;
        lines.push(`${key}: ${Array.isArray(value) ? value.join(", ") : value}`);
      }
      proxySocket.on("error", () => socket.destroy());
      socket.on("error", () => proxySocket.destroy());
      try {
        socket.write(`${lines.join("\r\n")}\r\n\r\n`);
        if (head.length) proxySocket.write(head);
        if (proxyHead.length) socket.write(proxyHead);
        proxySocket.pipe(socket).pipe(proxySocket);
      } catch {
        socket.destroy();
        proxySocket.destroy();
      }
    });
    proxy.on("error", () => socket.destroy());
    proxy.end();
  });
}

function bindBoardProxy(server: ViteDevServer | PreviewServer) {
  attachBoardProxy(server.middlewares);
  const httpServer = server.httpServer as http.Server | null;
  attachBoardWs(httpServer);
  httpServer?.on("listening", () => attachBoardWs(httpServer));
}

function boardProxy(): Plugin {
  return {
    name: "board-proxy",
    configureServer(server: ViteDevServer) {
      bindBoardProxy(server);
    },
    configurePreviewServer(server: PreviewServer) {
      bindBoardProxy(server);
    },
  };
}

const portalProxy = {
  "/directapi": {
    target: "https://sensecap.seeed.cc",
    changeOrigin: true,
    secure: true,
  },
};

export default {
  plugins: [react(), boardProxy()],
  server: {
    watch: { usePolling: true },
    proxy: portalProxy,
  },
  preview: {
    proxy: portalProxy,
  },
};
