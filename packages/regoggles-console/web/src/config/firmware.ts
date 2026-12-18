/** Same SenseCAP catalog as reSpeaker; SKU is the product-specific field. */
export const firmwareSku = "regoggles";

const releaseCatalog = "https://sensecap.seeed.cc/directapi/";

/** `directapi` answers without a SenseCraft login, which this page has none of. */
export function catalogBase(): string {
  const local =
    window.location.hostname === "127.0.0.1" || window.location.hostname === "localhost";
  return local ? "/directapi/" : releaseCatalog;
}
