import { catalogBase, firmwareSku } from "../config/firmware";

export interface CloudFirmware {
  resourceVer: string;
  resourceUrl: string;
  resourceName: string | null;
  resourceDesc: string | null;
  mustUpdate: boolean;
}

function textOf(value: unknown): string {
  if (value == null) return "";
  const text = String(value).trim();
  return text === "null" ? "" : text;
}

function pick(row: Record<string, unknown>, keys: string[]): string {
  for (const key of keys) {
    const text = textOf(row[key]);
    if (text) return text;
  }
  return "";
}

function asRecord(value: unknown): Record<string, unknown> | null {
  return value && typeof value === "object" && !Array.isArray(value)
    ? (value as Record<string, unknown>)
    : null;
}

function firmwareMap(data: unknown): Record<string, unknown> | null {
  const row = asRecord(data);
  if (!row) return null;
  const inner = row.firmware ?? row.data ?? row.result ?? row.info;
  return asRecord(inner) ?? row;
}

export function parseCloudFirmware(json: Record<string, unknown>): CloudFirmware | null {
  const resourceVer = pick(json, [
    "resource_ver",
    "new_version",
    "latest_ver",
    "target_ver",
    "version",
    "resourceVer",
  ]);
  const resourceUrl = pick(json, [
    "resource_url",
    "url",
    "download_url",
    "package_url",
    "resourceUrl",
  ]);
  if (!resourceVer || !resourceUrl) return null;
  const mustRaw = json.must_update ?? json.force_update ?? json.need_update;
  return {
    resourceVer,
    resourceUrl,
    resourceName: pick(json, ["resource_name", "name", "resourceName"]) || null,
    resourceDesc: pick(json, ["resource_desc", "desc", "description", "resourceDesc"]) || null,
    mustUpdate: mustRaw === true || mustRaw === 1 || String(mustRaw).toLowerCase() === "true",
  };
}

/** Latest board package. Null when the catalog has nothing for this SKU (`data: {}`). */
export async function checkCloudFirmware(
  currentVersion: string,
  sku = firmwareSku,
): Promise<CloudFirmware | null> {
  const query = new URLSearchParams({ sku, version: currentVersion.trim() });
  const response = await fetch(`${catalogBase()}hardware/get_new_version?${query.toString()}`, {
    headers: { Accept: "application/json" },
  });
  const body = asRecord(await response.json().catch(() => null)) ?? {};
  const code = Number(body.code ?? -1);
  // The published catalog uses 10021 when this version has no newer package.
  if (code === 10021) return null;
  if (code !== 0) throw new Error(`firmware catalog failed (${code})`);
  const data = firmwareMap(body.data);
  if (!data) return null;
  return parseCloudFirmware(data);
}

function siblingUrl(resourceUrl: string, filename: string): string {
  const base = new URL(resourceUrl);
  const parts = base.pathname.split("/").filter(Boolean);
  if (parts.length) parts.pop();
  parts.push(filename);
  base.pathname = `/${parts.map(encodeURIComponent).join("/")}`;
  return base.toString();
}

export async function downloadCloudFirmware(info: CloudFirmware): Promise<File> {
  const description = await fetch(info.resourceUrl);
  if (!description.ok) throw new Error(`firmware description failed (${description.status})`);
  const raw = await description.text();
  let decoded: unknown = raw;
  try {
    decoded = JSON.parse(raw) as unknown;
  } catch {
    decoded = null;
  }
  const row = asRecord(decoded) ?? {};
  const filename = pick(row, ["filename"]);
  if (!filename) throw new Error("firmware description is missing filename");
  const binary = await fetch(siblingUrl(info.resourceUrl, filename));
  if (!binary.ok) throw new Error(`firmware download failed (${binary.status})`);
  const blob = await binary.blob();
  return new File([blob], filename);
}
