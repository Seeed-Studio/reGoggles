/**
 * Dotted version comparison for the firmware catalog.
 *
 * Board builds are `X.Y.Z`; companion builds are date serials (`2026120706`).
 * Both compare per numeric segment, so a catalog that still lists an older
 * build cannot read as an update.
 *
 * Returns `null` when either side is not numeric, so the caller can fall back
 * to plain inequality.
 */
export function compareVersions(left: string, right: string): number | null {
  const a = segments(left);
  const b = segments(right);
  if (!a || !b) return null;
  const length = Math.max(a.length, b.length);
  for (let i = 0; i < length; i += 1) {
    const l = i < a.length ? a[i] : 0;
    const r = i < b.length ? b[i] : 0;
    if (l !== r) return l > r ? 1 : -1;
  }
  return 0;
}

/** Catalog version is a real upgrade, not a downgrade or a rename. */
export function isNewerVersion(candidate: string, current: string): boolean {
  const order = compareVersions(candidate, current);
  if (order == null) return candidate.trim() !== current.trim();
  return order > 0;
}

function segments(raw: string): number[] | null {
  const text = raw.trim();
  if (!text) return null;
  const out: number[] = [];
  for (const part of text.split(/[.\-+]/)) {
    if (!part) return null;
    const digits = /^\d+/.exec(part)?.[0];
    if (!digits) return null;
    out.push(Number(digits));
  }
  return out.length ? out : null;
}
