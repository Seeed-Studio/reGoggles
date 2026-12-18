export interface WorkspacePage {
  id: "status" | "preview" | "files" | "terminal";
  path: string;
  end?: boolean;
}

export const workspacePages: WorkspacePage[] = [
  { id: "status", path: "/", end: true },
  { id: "preview", path: "/preview" },
  { id: "files", path: "/files" },
  { id: "terminal", path: "/terminal" },
];

export const workspaceTabs: WorkspacePage[] = workspacePages;
