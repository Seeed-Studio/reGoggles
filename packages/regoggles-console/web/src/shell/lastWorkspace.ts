let last = "/";

/** The workspace tab (status, preview, files, terminal) the user was last on. */
export function rememberWorkspace(path: string) {
  last = path || "/";
}

export function lastWorkspace(): string {
  return last;
}
