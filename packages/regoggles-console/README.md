# regoggles-console — the user console

The console users open at `http://<glasses>/`: the regoggles-web single page
application (Vite + React + TypeScript) in `web/`, served by regogglesd from
`/usr/share/regoggles/console/`. The engineering console is a separate
package, `regoggles-console-debug`, behind the unlisted path `/debug`.

- Build: the OpenWrt package copies `web/` and runs `npm ci && npm run build`
  with the build host's node (about 10 s); `node_modules` never lands in the
  tree, and `npm run build` type-checks first.
- Develop: `cd web && npm install && npm run dev`, then open the URL Vite
  prints. In dev the page counts as local: Vite proxies `/v1`, `/offer` and
  `/portalapi` to the glasses (default 192.168.9.1, or `?board=<ip>`) and to
  the Seeed portal.
- On the glasses the page is not local: it calls `http://<device>/v1/...`
  directly and takes the glasses that served it as its one device
  (`servingBoard()` in `src/model/board.ts`).
- The gateway reads the files per request (ETag / 304; `assets/` is cached as
  immutable), so replacing them needs no restart.

Origin: the internal regoggles-web repository, maintained here since
the 0.0.9 console rewrite.
