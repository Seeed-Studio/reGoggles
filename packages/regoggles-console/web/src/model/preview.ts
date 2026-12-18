export type PreviewNotice =
  | {
      code:
        | "idle"
        | "badHost"
        | "offering"
        | "waiting"
        | "playing"
        | "iceFailed"
        | "stopped"
        | "noOffer"
        | "noAnswer"
        | "noPicture"
        | "noElement"
        | "notStreaming";
    }
  | { code: "failed"; detail?: string }
  | { code: "unreachable"; host: string };
