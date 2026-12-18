import { useEffect, useRef } from "react";

/** The design prototype's interactive goggles, including its entrance move. */
export function GogglesStage() {
  const ref = useRef<HTMLDivElement>(null);

  useEffect(() => {
    const node = ref.current;
    if (!node) return;
    let gone = false;
    let handle: { dispose: () => void } | undefined;
    const load = new Function(
      "return import('/studio/studio-goggles-3d.js')",
    ) as () => Promise<{
      mountGoggles3D: (
        container: HTMLElement,
        options: { preset: string; interactive: boolean; onReady: () => void },
      ) => { dispose: () => void };
    }>;
    void load().then((mod) => {
      if (gone) return;
      handle = mod.mountGoggles3D(node, {
        preset: "pc",
        interactive: true,
        onReady: () => node.parentElement?.classList.add("has-3d"),
      });
    });
    return () => {
      gone = true;
      handle?.dispose();
      node.parentElement?.classList.remove("has-3d");
    };
  }, []);

  return <div ref={ref} className="studio-web-3d-stage" />;
}
