/**
 * The glasses' own id, the same one firmware discovery uses.
 *
 * `sys.info` `serial` is the device-tree serial, or the SoC serial's first
 * 16 characters. mDNS instance is `reGoggles-` plus the first 8 of that
 * serial. A new Wi-Fi address does not change either one.
 * `reGoggles-regoggles` is the firmware fallback when no serial exists, so
 * it is not unique and must not collapse two rows.
 */
export const ANONYMOUS_INSTANCE = "reGoggles-regoggles";

export function instanceFromSerial(serial: string | null | undefined): string | null {
  const text = serial?.trim() ?? "";
  if (!text) return null;
  return `reGoggles-${text.slice(0, 8)}`;
}

function cleanInstance(value: string | null | undefined): string | null {
  const text = value?.trim() ?? "";
  if (!text || text === ANONYMOUS_INSTANCE) return null;
  return text;
}

export function sameGlasses(
  a: { serial?: string | null; instance?: string | null },
  b: { serial?: string | null; instance?: string | null },
): boolean {
  const serialA = a.serial?.trim().toLowerCase() ?? "";
  const serialB = b.serial?.trim().toLowerCase() ?? "";
  if (serialA && serialB) return serialA === serialB;
  const instanceA = cleanInstance(a.instance) ?? (serialA ? instanceFromSerial(serialA) : null);
  const instanceB = cleanInstance(b.instance) ?? (serialB ? instanceFromSerial(serialB) : null);
  if (!instanceA || !instanceB) return false;
  return instanceA.toLowerCase() === instanceB.toLowerCase();
}
