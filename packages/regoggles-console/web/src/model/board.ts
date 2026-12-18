/**
 * The one address the glasses answer on over a direct link.
 *
 * Firmware v0.0.4 (`af85b9a`) made the USB gadget CDC NCM by default and gave
 * it the *same* address as the hotspot (`usb-mode.sh`):
 *   ifconfig usb0 192.168.9.1 netmask 255.255.255.255
 * so a browser cannot tell the two apart — and must not try. Never branch on
 * "is this the USB address"; the cable and the hotspot are one endpoint.
 *
 * When the glasses join a router (STA) the address comes from that router's
 * DHCP pool instead, which is why the client always stores whatever the user
 * typed rather than assuming this constant.
 */
export const HOTSPOT_HOST = "192.168.9.1";

/**
 * The address the old EVT2 test firmware used for its USB network. Kept only
 * to recognise and drop stale saved devices; nothing connects here any more.
 */
export const LEGACY_USB_HOST = "192.168.7.2";

export const OFFER_PORT = 8090;
export const RTSP_PORT = 8554;
export const RTSP_PATH = "/ch0";

export function rtspUrl(host: string, cam = 0, dual = false): string {
  const port = cam === 1 || dual ? 8555 : RTSP_PORT;
  const path = cam === 1 ? "/ch1" : RTSP_PATH;
  return `rtsp://${host}:${port}${path}`;
}

const IPV4 =
  /^(?:25[0-5]|2[0-4]\d|[01]?\d\d?)(?:\.(?:25[0-5]|2[0-4]\d|[01]?\d\d?)){3}$/;

export function isBoardHost(value: string): boolean {
  return IPV4.test(value);
}

export function isManagedHost(host: string): boolean {
  return isBoardHost(host);
}

/** The address this page was served from, when the glasses served it.
 * USB and the hotspot are that device, so the password row does not depend
 * on this browser having saved an address before. */
export function servingBoard(): string | null {
  if (import.meta.env.DEV) return null;
  const name = location.hostname;
  return name !== "localhost" && name !== "127.0.0.1" && isBoardHost(name) ? name : null;
}

/**
 * How the page reaches the glasses, for labels only. The USB NCM port carries
 * the hotspot's address since v0.0.4, so this reports "direct" for that shared
 * address and "lan" for anything a router handed out. It must never be used to
 * decide which commands are safe to send — see `HOTSPOT_HOST`.
 */
export type LinkKind = "direct" | "lan";

export function linkKindOf(host: string): LinkKind {
  return host === HOTSPOT_HOST ? "direct" : "lan";
}
