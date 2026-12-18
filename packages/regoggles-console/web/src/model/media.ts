export function looksLikeJpeg(bytes: Uint8Array): boolean {
  return bytes.length >= 2 && bytes[0] === 0xff && bytes[1] === 0xd8;
}

export function isGalleryKind(kind: string): boolean {
  return kind === "video" || kind === "photo" || kind === "audio";
}

export function tagsFromRole(role: string | null | undefined): string[] {
  if (role === "leftVideo") return ["Camera1"];
  if (role === "rightVideo") return ["Camera2"];
  if (role === "imu") return ["IMU"];
  return [];
}

export function tagsFromName(name: string): string[] {
  const lower = name.toLowerCase();
  return [
    ...(lower.includes("camera1") || lower.includes("cam1") ? ["Camera1"] : []),
    ...(lower.includes("camera2") || lower.includes("cam2") ? ["Camera2"] : []),
    ...(/(^|[^a-z])imu([^a-z]|$)/.test(lower) ? ["IMU"] : []),
    ...(/(^|[^a-z])tof([^a-z]|$)/.test(lower) ? ["TOF"] : []),
  ];
}

export function moduleTagsFor(
  files: { title: string; streamRole?: string | null; modalityTags?: string[]; children?: { name: string }[] }[],
): string[] {
  const names = new Set<string>();
  for (const file of files) {
    for (const tag of file.modalityTags ?? []) names.add(tag);
    for (const tag of tagsFromRole(file.streamRole)) names.add(tag);
    for (const tag of tagsFromName(file.title)) names.add(tag);
    for (const child of file.children ?? []) {
      for (const tag of tagsFromName(child.name)) names.add(tag);
    }
  }
  return ["Camera1", "Camera2", "IMU", "TOF"].filter((tag) => names.has(tag));
}
