/// <reference types="vite/client" />

declare module "/studio/studio-goggles-3d.js" {
  export function mountGoggles3D(
    container: HTMLElement,
    options?: {
      onReady?: () => void;
      interactive?: boolean;
      preset?: string;
    },
  ): { dispose: () => void; replay: () => void };
}
