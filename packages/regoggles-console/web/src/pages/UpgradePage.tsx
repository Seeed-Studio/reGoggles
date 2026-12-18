import { useEffect, useRef, useState } from "react";
import { useNavigate } from "react-router-dom";
import {
  cancelOta,
  installFirmware,
  listOtaImages,
  otaTargetOf,
  readInstallState,
  readModuleVersion,
  readOtaStatus,
  readPy32Status,
  readWqStatus,
  rebootDevice,
  rollbackOta,
  uploadFirmware,
  wqBundledOf,
  type OtaLocalImage,
  type OtaTarget,
  type Py32Status,
  type WqBundled,
} from "../client/device";
import {
  checkCloudFirmware,
  downloadCloudFirmware,
  type CloudFirmware,
} from "../client/firmwareCatalog";
import { firmwareSku } from "../config/firmware";
import { DeviceHttpError } from "../client/http";
import { moduleOtaFailedText } from "../i18n/text";
import { useI18n } from "../i18n/useI18n";
import { linkKindOf } from "../model/board";
import { formatBytes, upgradeGate } from "../model/format";
import { isNewerVersion } from "../model/version";
import { useBoardStore } from "../store/useBoardStore";
import { ConfirmDialog } from "./ConfirmDialog";
import { DeviceSettingFrame, SettingRow, SheetCard } from "./DeviceSettingFrame";
import { Notice } from "./PageFrame";
import { useNotice } from "./useNotice";

export function UpgradePage() {
  const host = useBoardStore((state) => state.host);
  const facts = useBoardStore((state) => state.facts);
  const link = useBoardStore((state) => state.link);
  const lastOta = useBoardStore((state) => state.lastOta);
  const refresh = useBoardStore((state) => state.refresh);
  const navigate = useNavigate();
  const { t } = useI18n();
  const { notice, tone, run } = useNotice();
  const [boardPack, setBoardPack] = useState<File | null>(null);
  const [wqPack, setWqPack] = useState<File | null>(null);
  const [modulePack, setModulePack] = useState<File | null>(null);
  const [cameraPack, setCameraPack] = useState<File | null>(null);
  const [cloudBoard, setCloudBoard] = useState<CloudFirmware | null>(null);
  /// Same for the board row: an empty catalog answer is not "up to date".
  const [boardCloudNote, setBoardCloudNote] = useState<string | null>(null);
  const [checked, setChecked] = useState(false);
  const [checking, setChecking] = useState(false);
  const [slot, setSlot] = useState("");
  const [otherSlot, setOtherSlot] = useState("");
  const [images, setImages] = useState<OtaLocalImage[]>([]);
  const [installId, setInstallId] = useState<number | null>(null);
  const [confirmRollback, setConfirmRollback] = useState(false);
  const [confirmCancelModule, setConfirmCancelModule] = useState(false);
  const [gateNote, setGateNote] = useState<string | null>(null);
  const [busy, setBusy] = useState(false);
  const [phase, setPhase] = useState<"idle" | "uploading" | "installing" | "done">("idle");
  const [percent, setPercent] = useState(0);
  const [rebootHint, setRebootHint] = useState<string | null>(null);
  const [doneTarget, setDoneTarget] = useState<OtaTarget | null>(null);
  const [back, setBack] = useState(false);
  const [checkingBack, setCheckingBack] = useState(false);
  const doneAt = useRef(0);
  const sawReboot = useRef(false);
  /** Version on the card when this install finished, so the later refresh can tell a new build from a reread of the old one. */
  const versionBefore = useRef<string | null>(null);
  const [companion, setCompanion] = useState("");
  const [wqBundled, setWqBundled] = useState<WqBundled | null>(null);
  const [moduleVersion, setModuleVersion] = useState<string | null>(null);
  const [camera, setCamera] = useState<Py32Status | null>(null);
  const inFlight = phase === "uploading" || phase === "installing";
  const finished = phase === "done";
  const takeWq = (row: Record<string, unknown> | null) => {
    setCompanion(String(row?.fw ?? "").trim());
    setWqBundled(wqBundledOf(row));
  };
  useEffect(() => {
    void readWqStatus(host)
      .then(takeWq)
      .catch(() => takeWq(null));
    void readModuleVersion(host).then(setModuleVersion).catch(() => setModuleVersion(null));
    void readPy32Status(host).then(setCamera).catch(() => setCamera(null));
  }, [host]);

  /**
   * What to tell the user while an install lands. The SAMD21 module resets
   * itself and rebinds its driver without touching the board, so reusing the
   * board's "wait for it to reboot" copy would be wrong — and the page would
   * poll for a reboot that never comes.
   */
  const waitCopy = (target: OtaTarget): string => {
    if (target === "wq") return t.upgrade.waitRebootWq;
    if (target === "samd21") return t.upgrade.waitModule;
    if (target === "py32") return t.upgrade.waitCamera;
    return t.upgrade.waitReboot;
  };

  useEffect(() => {
    if (finished || back) return;
    if (!lastOta) return;
    const target = otaTargetOf(lastOta.target);
    // Only follow the install this page accepted. A leftover `lastOta` from
    // another client (or a previous visit) must not drag an idle page into
    // "installing" / "done".
    if (
      installId == null ||
      lastOta.installId == null ||
      lastOta.installId !== installId
    ) {
      return;
    }
    if (lastOta.state === "installing") {
      setPhase("installing");
      setPercent(Math.max(0, Math.min(100, lastOta.pct)));
      setDoneTarget(target);
    }
    // A board `done` still needs the reboot that watchInstall sends.
    if (lastOta.state === "done" && target !== "board") {
      finishInstall(waitCopy(target), target);
    }
    if (lastOta.state === "failed") {
      setPhase("idle");
      setPercent(0);
      setBusy(false);
      if (target !== "samd21") {
        setGateNote(t.events.otaFailed);
        return;
      }
      void readInstallState(host, "samd21")
        .then((live) => {
          setGateNote(moduleOtaFailedText(t, live.error) ?? t.events.otaFailed);
        })
        .catch(() => setGateNote(t.events.otaFailed));
    }
  }, [lastOta, host, t, finished, back, installId]);
  useEffect(() => {
    if (!finished) {
      sawReboot.current = false;
      return;
    }
    if (link === "down") sawReboot.current = true;
    if (link === "up" && sawReboot.current) setBack(true);
  }, [finished, link]);
  useEffect(() => {
    let live = true;
    const tick = async () => {
      if (!live || Date.now() - doneAt.current < 20000) return;
      if (await probeBack()) {
        if (live) setBack(true);
      }
    };
    const timer = window.setInterval(() => void tick(), 8000);
    const first = window.setTimeout(() => void tick(), 20000);
    return () => {
      live = false;
      window.clearInterval(timer);
      window.clearTimeout(first);
    };
  }, [finished, back, host]);
  const gate = upgradeGate(facts);
  const storageKnown = facts?.storageUsed != null && facts.storageTotal != null;
  const storageFree = storageKnown
    ? formatBytes(Math.max(0, (facts?.storageTotal ?? 0) - (facts?.storageUsed ?? 0)))
    : "";
  const usbUp = link === "up" && linkKindOf(host) === "direct";
  const lanUp = link === "up" && !usbUp;
  const current = facts?.firmware ?? "";
  const hasCloudBoard = Boolean(
    cloudBoard && cloudBoard.resourceVer && isNewerVersion(cloudBoard.resourceVer, current),
  );
  const headline =
    hasCloudBoard && cloudBoard ? cloudBoard.resourceVer : facts?.firmware ?? t.chrome.unknown;
  const currentLine = facts?.firmware
    ? facts.firmwareBuild
      ? t.upgrade.heroCurrentBuild(facts.firmware, facts.firmwareBuild)
      : t.upgrade.heroCurrent(facts.firmware)
    : t.chrome.unknown;
  const boardImages = images.filter((image) => image.target === "board");
  const wqImages = images.filter((image) => image.target === "wq");
  const moduleImages = images.filter((image) => image.target === "samd21");
  const cameraImages = images.filter((image) => image.target === "py32");
  const cameraReady = camera?.present === true && camera.bootloader;
  const modulePresent = moduleVersion != null && moduleVersion !== "";

  const cloudError = (error: unknown) => {
    const message = error instanceof Error ? error.message : String(error);
    if (message.includes("token invalid")) return t.upgrade.needLogin;
    if (message.includes("permission")) return t.upgrade.denied;
    throw error;
  };

  const sleep = (ms: number) => new Promise((resolve) => window.setTimeout(resolve, ms));

  const finishInstall = (message: string, target: OtaTarget) => {
    versionBefore.current =
      target === "py32"
        ? (camera?.version ?? null)
        : target === "samd21"
          ? moduleVersion
          : target === "wq"
            ? companion
            : (facts?.firmware ?? null);
    if (target === "py32") setCameraPack(null);
    else if (target === "samd21") setModulePack(null);
    else if (target === "wq") setWqPack(null);
    else setBoardPack(null);
    setGateNote(null);
    setPhase("done");
    setPercent(100);
    setRebootHint(message);
    setDoneTarget(target);
    setBack(false);
    doneAt.current = Date.now();
    return message;
  };

  // A camera-bridge or module install leaves the board up, so the new version
  // is read here. Board and companion still wait until the glasses come back.
  useEffect(() => {
    const staysUp = doneTarget === "py32" || doneTarget === "samd21";
    if (!finished || doneTarget == null) return;
    if (!staysUp && !back) return;
    let live = true;
    const before = versionBefore.current;
    const pause = (ms: number) => new Promise<void>((resolve) => window.setTimeout(resolve, ms));
    const pull = async (): Promise<string | null> => {
      if (doneTarget === "py32") {
        const next = await readPy32Status(host).catch(() => null);
        if (!live) return null;
        if (next) setCamera(next);
        return next?.version ?? null;
      }
      if (doneTarget === "samd21") {
        const next = await readModuleVersion(host).catch(() => null);
        if (!live) return null;
        setModuleVersion(next);
        return next;
      }
      if (doneTarget === "wq") {
        try {
          const row = await readWqStatus(host);
          const fw = String(row.fw ?? "").trim();
          if (!live) return null;
          takeWq(row);
          return fw || null;
        } catch {
          return null;
        }
      }
      try {
        await refresh();
      } catch {
        return null;
      }
      if (!live) return null;
      return useBoardStore.getState().facts?.firmware ?? null;
    };
    const run = async () => {
      for (let i = 0; i < 5 && live; i += 1) {
        const next = await pull();
        if (!live) return;
        if (next && next !== before) return;
        if (i < 4) await pause(3000);
      }
    };
    void run();
    return () => {
      live = false;
    };
  }, [finished, back, doneTarget, host, refresh]);

  const probeBack = async () => {
    try {
      await refresh();
    } catch {
      return false;
    }
    return useBoardStore.getState().link === "up";
  };

  /**
   * Follow one install on the board, companion, module, or camera bridge.
   *
   * otad bumps `install_id` when it accepts an install, and `done` only ever
   * follows a zero exit of that install. The previous job stays `done` until
   * the next one is accepted, so `done` counts only for the id the install
   * call returned, or, when the reply carried none, for an id newer than
   * `settledId` (the job that was already `done` before this attempt).
   *
   * A board install only flips the U-Boot env to the other slot; otad does
   * not reboot (docs/api/objects/ota.md: call `sys.reboot` after `done`). The
   * companion is reset by otad itself, and the two expansion chips reset on
   * their own.
   */
  const watchInstall = async (
    wantedId: number | null,
    target: OtaTarget,
    settledId: number | null,
  ) => {
    setPhase("installing");
    setGateNote(null);
    let sawThis = false;
    let stalled = 0;
    const finishBoard = async () => {
      // The link drops as the glasses go down, so a failed reply is expected.
      await rebootDevice(host).catch(() => undefined);
      return finishInstall(waitCopy(target), target);
    };
    for (let i = 0; i < 900; i += 1) {
      let live: { state: string; installId: number | null; pct: number; error: string | null };
      try {
        live = await readInstallState(host, target);
      } catch (error) {
        // Only the companion takes the glasses down by itself: otad resets
        // it after the commit. A board install stays up until this page
        // sends the reboot, so losing it mid-install is a real failure.
        if (
          target === "wq" &&
          sawThis &&
          error instanceof DeviceHttpError &&
          error.code === "unreachable"
        ) {
          return finishInstall(waitCopy(target), target);
        }
        throw error;
      }
      const { state, error: detail } = live;
      const id = live.installId;
      const pct = live.pct;
      const thisJob =
        id != null &&
        id > 0 &&
        (wantedId != null ? id === wantedId : settledId == null || id > settledId);
      if (thisJob && (state === "installing" || state === "done")) sawThis = true;
      if (sawThis && id != null && id > 0) setInstallId(id);
      if (state === "installing" && sawThis) {
        setPhase("installing");
        setGateNote(null);
        setPercent(Number.isFinite(pct) ? Math.max(0, Math.min(100, pct)) : 0);
        stalled = 0;
      }
      if (state === "done" && sawThis) {
        if (target === "board") return finishBoard();
        return finishInstall(waitCopy(target), target);
      }
      if (sawThis && state === "failed") {
        throw new DeviceHttpError("rejected", detail ?? "failed");
      }
      if (sawThis && state === "cancelled") {
        throw new DeviceHttpError("rejected", "cancelled");
      }
      if (!sawThis) {
        stalled += 1;
        if (stalled >= 20) {
          setPhase("idle");
          setPercent(0);
          throw new DeviceHttpError("rejected", "not-started");
        }
      }
      await sleep(1000);
    }
    throw new DeviceHttpError("rejected", "install timed out");
  };

  /**
   * Upload and install a picked package.
   *
   * The target comes from the row the user used, never from the bytes: firmware
   * v0.0.4 spools every upload as `regoggles-upload-*.swu` and a SAMD21 slot
   * image is an ordinary `.bin`, so a magic-number sniff would misroute a module
   * image to the companion installer.
   */
  const pushPackage = async (file: Blob, target: OtaTarget) => {
    const live = await readInstallState(host, target).catch(() => null);
    if (live?.state === "installing") {
      setPhase("installing");
      setGateNote(t.upgrade.stillInstalling);
      if (live.installId && live.installId > 0) setInstallId(live.installId);
      return watchInstall(
        live.installId && live.installId > 0 ? live.installId : null,
        target,
        null,
      );
    }
    const settledId =
      live?.state === "done" && live.installId && live.installId > 0 ? live.installId : null;
    setPhase("uploading");
    setPercent(0);
    setRebootHint(null);
    setGateNote(null);
    const path = await uploadFirmware(host, file, (ratio) => {
      setPercent(Math.round(ratio * 100));
    });
    setPhase("installing");
    setPercent(0);
    try {
      const accepted = await installFirmware(host, path, target);
      const acceptedId = Number(asInstallId(accepted));
      const acceptedOk = Number.isFinite(acceptedId) && acceptedId > 0;
      return watchInstall(acceptedOk ? acceptedId : null, target, settledId);
    } catch (error) {
      const detail = error instanceof DeviceHttpError ? error.detail : "";
      if (!detail.includes("already")) throw error;
      const current = await readInstallState(host, target).catch(() => null);
      if (current?.state !== "installing") throw error;
      setGateNote(t.upgrade.stillInstalling);
      if (current.installId && current.installId > 0) setInstallId(current.installId);
      return watchInstall(
        current.installId && current.installId > 0 ? current.installId : null,
        target,
        null,
      );
    }
  };

  const blockedGate = () => {
    if (gate === "storage") {
      setGateNote(t.upgrade.storage);
      return true;
    }
    // Unknown eMMC is normal on this board. A picked .swu can still go.
    return false;
  };

  const pickFile = (target: OtaTarget, file: File | null) => {
    if (target === "wq") setWqPack(file);
    else if (target === "samd21") setModulePack(file);
    else if (target === "py32") setCameraPack(file);
    else setBoardPack(file);
    setGateNote(null);
    setPhase("idle");
    setPercent(0);
    setRebootHint(null);
    setDoneTarget(null);
    setBack(false);
    setInstallId(null);
  };

  const installOnDevice = (path: string, target: OtaTarget) => {
    void run(async () => {
      const prior = await readInstallState(host, target).catch(() => null);
      if (prior?.state === "installing") {
        setGateNote(t.upgrade.stillInstalling);
        if (prior.installId && prior.installId > 0) setInstallId(prior.installId);
        return watchInstall(
          prior.installId && prior.installId > 0 ? prior.installId : null,
          target,
          null,
        );
      }
      const settledId =
        prior?.state === "done" && prior.installId && prior.installId > 0 ? prior.installId : null;
      const accepted = await installFirmware(host, path, target);
      const acceptedId = Number(asInstallId(accepted));
      const acceptedOk = Number.isFinite(acceptedId) && acceptedId > 0;
      return watchInstall(acceptedOk ? acceptedId : null, target, settledId);
    });
  };

  const startTarget = (target: OtaTarget) => {
    if (busy || inFlight) return;
    const pack =
      target === "wq"
        ? wqPack
        : target === "samd21"
          ? modulePack
          : target === "py32"
            ? cameraPack
            : boardPack;
    // Only the board has a cloud catalog; the companion and the module install
    // strictly from a package already on the device.
    const cloud = target === "board" ? cloudBoard : null;
    const hasCloud = target === "board" && hasCloudBoard;
    if (!pack && !hasCloud) {
      setGateNote(t.upgrade.unchecked);
      return;
    }
    if (blockedGate()) return;
    setBusy(true);
    void run(async () => {
      try {
        if (pack) return pushPackage(pack, target);
        if (!cloud) return t.upgrade.unchecked;
        setPhase("uploading");
        setGateNote(null);
        const file = await downloadCloudFirmware(cloud);
        setBoardPack(file);
        return pushPackage(file, "board");
      } catch (error) {
        setPhase("idle");
        setPercent(0);
        setRebootHint(null);
        setDoneTarget(null);
        throw error;
      } finally {
        setBusy(false);
      }
    });
  };

  const checkCloud = () => {
    setGateNote(null);
    setChecking(true);
    setBoardCloudNote(null);
    void run(async () => {
      try {
        const status = await readOtaStatus(host).catch(() => null);
        setSlot(String(status?.slot ?? ""));
        setOtherSlot(String(status?.inactive_slot ?? ""));
        const id = Number(status?.install_id);
        // A finished job stays `done` until the next one starts. Adopting that
        // id makes a leftover progress event look like this visit succeeded.
        setInstallId(
          String(status?.state ?? "") === "installing" && Number.isFinite(id) && id > 0
            ? id
            : null,
        );
        setImages(await listOtaImages(host).catch(() => []));
        takeWq(await readWqStatus(host).catch(() => null));
        setModuleVersion(await readModuleVersion(host).catch(() => null));
        // Only the board has a cloud SKU. The companion image ships inside
        // the board package and appears in the device's local package list.
        let info: CloudFirmware | null = null;
        try {
          info = await checkCloudFirmware(current, firmwareSku);
        } catch (error) {
          const message = error instanceof Error ? error.message : String(error);
          // A rejected login hides the whole catalog and needs the sign-in
          // flow; anything else is a lookup failure that must not read as
          // "already current".
          if (message.includes("token invalid") || message.includes("permission")) {
            throw error;
          }
          setChecked(true);
          setCloudBoard(null);
          setBoardCloudNote(cloudLookupReason(message));
          return t.upgrade.cloudBoardUnknown(cloudLookupReason(message));
        }
        setChecked(true);
        setCloudBoard(info);
        setBoardCloudNote(null);
        const boardNewer = Boolean(info && current && isNewerVersion(info.resourceVer, current));
        if (boardNewer && info) {
          return t.upgrade.available(info.resourceVer, current);
        }
        if (info && !current) return t.upgrade.latestOnly(info.resourceVer);
        return t.upgrade.upToDate(current || info?.resourceVer || "");
      } catch (error) {
        setChecked(true);
        return cloudError(error);
      } finally {
        setChecking(false);
      }
    });
  };

  /** Network vs. catalog rejection: the page must not claim "current". */
  const cloudLookupReason = (message: string): string => {
    if (message.includes("firmware catalog failed")) return message;
    if (message.includes("Failed to fetch") || message.includes("NetworkError")) {
      return t.upgrade.cloudUnreachable;
    }
    return message;
  };

  return (
    <DeviceSettingFrame title={t.deviceMenu.firmware} note={t.upgrade.note}>
      <section className="studio-web-ota-hero">
        <div className="studio-web-ota-hero-left">
          <span className="studio-web-ota-icon" aria-hidden="true">
            <svg viewBox="0 0 256 256">
              <path d="M224,152v56a16,16,0,0,1-16,16H48a16,16,0,0,1-16-16V152a8,8,0,0,1,16,0v56H208V152a8,8,0,0,1,16,0ZM93.66,85.66,120,59.31V152a8,8,0,0,0,16,0V59.31l26.34,26.35a8,8,0,0,0,11.32-11.32l-40-40a8,8,0,0,0-11.32,0l-40,40A8,8,0,0,0,93.66,85.66Z" />
            </svg>
          </span>
          <div className="studio-web-ota-hero-text">
            <div className="studio-web-ota-title-row">
              <strong>{headline}</strong>
              {hasCloudBoard ? <span className="studio-web-ota-pill">{t.upgrade.foundNew}</span> : null}
            </div>
            <p>{currentLine}</p>
          </div>
        </div>
      </section>
      {companion || (modulePresent && moduleVersion) || slot || otherSlot ? (
        <SheetCard>
          {companion ? <SettingRow label={t.upgrade.companion} value={companion} /> : null}
          {modulePresent && moduleVersion ? (
            <SettingRow label={t.upgrade.module} value={moduleVersion} />
          ) : null}
          {slot ? <SettingRow label={t.upgrade.slot} value={slot} /> : null}
          {otherSlot ? <SettingRow label={t.upgrade.otherSlot} value={otherSlot} /> : null}
        </SheetCard>
      ) : null}
      <section className="studio-web-ota-card">
        <h3>{t.upgrade.checkTitle}</h3>
        <div className="studio-web-ota-checks">
          <div className={link === "up" ? "studio-web-ota-check-row" : "studio-web-ota-check-row is-off"}>
            <i aria-hidden="true">
              <svg viewBox="0 0 256 256">
                <path d="M229.66,77.66l-128,128a8,8,0,0,1-11.32,0l-56-56a8,8,0,0,1,11.32-11.32L96,188.69,218.34,66.34a8,8,0,0,1,11.32,11.32Z" />
              </svg>
            </i>
            <strong>{t.upgrade.checkUsb}</strong>
            <span>
              {usbUp ? t.upgrade.checkUsbReady : lanUp ? t.upgrade.checkLanReady : t.upgrade.checkLinkDown}
            </span>
          </div>
          <div className={gate === "ready" ? "studio-web-ota-check-row" : "studio-web-ota-check-row is-off"}>
            <i aria-hidden="true">
              <svg viewBox="0 0 256 256">
                <path d="M229.66,77.66l-128,128a8,8,0,0,1-11.32,0l-56-56a8,8,0,0,1,11.32-11.32L96,188.69,218.34,66.34a8,8,0,0,1,11.32,11.32Z" />
              </svg>
            </i>
            <strong>{t.upgrade.checkStorage}</strong>
            <span>
              {!storageKnown
                ? t.upgrade.checkUnknown
                : gate === "ready"
                  ? t.upgrade.checkStorageOk(storageFree)
                  : t.upgrade.checkStorageLow(storageFree)}
            </span>
          </div>
        </div>
      </section>
      <p className="studio-web-ota-warn">{t.upgrade.checkWarn}</p>
      <SheetCard>
        <div className="ota-head">
          <span className="ota-mark" aria-hidden="true">
            <svg width="18" height="18" viewBox="0 0 24 24" fill="none" stroke="currentColor" strokeWidth="1.8">
              <rect x="4" y="4" width="16" height="16" rx="2" />
              <path d="M8 8h8M8 12h8M8 16h5" />
            </svg>
          </span>
          <b>{t.upgrade.boardTitle}</b>
          <button type="button" onClick={checkCloud}>
            {t.upgrade.check}
          </button>
        </div>
        <div className="ota-body">
          {checking ? (
            <p className="ota-status">{t.upgrade.checking}</p>
          ) : hasCloudBoard && cloudBoard ? (
            <>
              <strong>{cloudBoard.resourceVer}</strong>
              {cloudBoard.resourceDesc ? <p className="sheet-hint">{cloudBoard.resourceDesc}</p> : null}
            </>
          ) : boardCloudNote ? (
            <p className="ota-status">{t.upgrade.cloudBoardUnknown(boardCloudNote)}</p>
          ) : checked ? (
            <p className="ota-status">{t.upgrade.upToDate(current || catalogFallback(cloudBoard))}</p>
          ) : (
            <p className="sheet-hint">{t.upgrade.unchecked}</p>
          )}
        </div>
        <div className="ota-target">
          <div className="sheet-edit">
            <label className="file">
              {t.upgrade.pickBoard}
              <input
                type="file"
                accept=".swu,.zip"
                onChange={(event) => pickFile("board", event.target.files?.[0] ?? null)}
              />
            </label>
          </div>
          {boardPack ? <p className="sheet-hint">{t.upgrade.selected(boardPack.name)}</p> : null}
          {boardImages.length > 0 && !finished
            ? boardImages.map((image) => (
                <div key={image.path} className="sheet-edit">
                  <p className="sheet-hint">
                    {image.path.split("/").pop()} · {formatBytes(image.sizeBytes)}
                  </p>
                  <button type="button" onClick={() => void installOnDevice(image.path, "board")}>
                    {t.upgrade.installLocal}
                  </button>
                </div>
              ))
            : null}
          {finished || (!boardPack && !hasCloudBoard) ? null : (
            <div className="ota-target-actions">
              <button
                type="button"
                className="primary"
                disabled={busy || inFlight}
                onClick={() => startTarget("board")}
              >
                {busy || inFlight
                  ? t.upgrade.startBusy
                  : boardPack
                    ? t.upgrade.startBoard
                    : t.upgrade.downloadBoard}
              </button>
            </div>
          )}
        </div>
      </SheetCard>
      <SheetCard>
        <div className="ota-head">
          <span className="ota-mark" aria-hidden="true">
            <svg width="18" height="18" viewBox="0 0 24 24" fill="none" stroke="currentColor" strokeWidth="1.8">
              <path d="M7 18a5 5 0 0 1 .7-9.9A7 7 0 0 1 20 11a4 4 0 0 1-1 7H7Z" />
            </svg>
          </span>
          <b>{t.upgrade.wqTitle}</b>
        </div>
        <div className="ota-body">
          {companion ? (
            <>
              <p className="ota-status">{t.upgrade.companionNow(companion)}</p>
              {wqBundled?.updateAvailable ? (
                <p className="sheet-hint">{t.upgrade.wqUpdate(companion, wqBundled.version)}</p>
              ) : wqImages.some(
                  (image) => image.version && isNewerVersion(image.version, companion),
                ) ? (
                <p className="sheet-hint">{t.upgrade.wqBundledNewer}</p>
              ) : null}
            </>
          ) : (
            <p className="sheet-hint">{t.upgrade.wqNoCloud}</p>
          )}
        </div>
        <div className="ota-target">
          {wqBundled?.updateAvailable && !finished ? (
            <div className="sheet-edit">
              <button
                type="button"
                disabled={busy || inFlight}
                onClick={() => void installOnDevice(wqBundled.path, "wq")}
              >
                {t.upgrade.updateTo(wqBundled.version)}
              </button>
            </div>
          ) : null}
          <div className="sheet-edit">
            <label className="file">
              {t.upgrade.pickWq}
              <input
                type="file"
                accept=".bin"
                onChange={(event) => pickFile("wq", event.target.files?.[0] ?? null)}
              />
            </label>
          </div>
          {wqPack ? <p className="sheet-hint">{t.upgrade.selected(wqPack.name)}</p> : null}
          {wqImages.length > 0 && !finished
            ? wqImages.map((image) => (
                <div key={image.path} className="sheet-edit">
                  <p className="sheet-hint">
                    {image.path.split("/").pop()} · {formatBytes(image.sizeBytes)}
                  </p>
                  <button type="button" onClick={() => void installOnDevice(image.path, "wq")}>
                    {t.upgrade.installLocal}
                  </button>
                </div>
              ))
            : null}
          {finished || !wqPack ? null : (
            <div className="ota-target-actions">
              <button
                type="button"
                className="primary"
                disabled={busy || inFlight}
                onClick={() => startTarget("wq")}
              >
                {busy || inFlight
                  ? t.upgrade.startBusy
                  : t.upgrade.startWq}
              </button>
            </div>
          )}
        </div>
      </SheetCard>
      <SheetCard>
        <div className="ota-head">
          <span className="ota-mark" aria-hidden="true">
            <svg width="18" height="18" viewBox="0 0 24 24" fill="none" stroke="currentColor" strokeWidth="1.8">
              <rect x="3" y="7" width="18" height="10" rx="2" />
              <path d="M7 12h3M12 12h5" />
            </svg>
          </span>
          <b>{t.upgrade.moduleTitle}</b>
        </div>
        <div className="ota-body">
          {modulePresent && moduleVersion ? (
            <p className="ota-status">{t.upgrade.moduleNow(moduleVersion)}</p>
          ) : (
            <p className="sheet-hint">{t.upgrade.moduleAbsent}</p>
          )}
        </div>
        <div className="ota-target">
          <div className="sheet-edit">
            <label className="file">
              {t.upgrade.pickModule}
              <input
                type="file"
                accept=".bin"
                onChange={(event) => pickFile("samd21", event.target.files?.[0] ?? null)}
              />
            </label>
          </div>
          {modulePack ? (
            <p className="sheet-hint">{t.upgrade.selected(modulePack.name)}</p>
          ) : null}
          {moduleImages.length > 0 && !finished
            ? moduleImages.map((image) => (
                <div key={image.path} className="sheet-edit">
                  <p className="sheet-hint">
                    {image.path.split("/").pop()} · {formatBytes(image.sizeBytes)}
                  </p>
                  <button
                    type="button"
                    onClick={() => void installOnDevice(image.path, "samd21")}
                  >
                    {t.upgrade.installLocal}
                  </button>
                </div>
              ))
            : null}
          {finished || !modulePack ? null : (
            <div className="ota-target-actions">
              <button
                type="button"
                className="primary"
                // The installer needs the module to answer on the bridge; with
                // slot 2 empty there is nothing to talk to.
                disabled={busy || inFlight || !modulePresent}
                onClick={() => startTarget("samd21")}
              >
                {busy || inFlight ? t.upgrade.startBusy : t.upgrade.startModule}
              </button>
            </div>
          )}
        </div>
      </SheetCard>
      <SheetCard>
        <div className="ota-head">
          <div className="ota-mark" aria-hidden="true">
            <svg width="18" height="18" viewBox="0 0 24 24" fill="none" stroke="currentColor" strokeWidth="1.8">
              <path d="M4 8h16v10H4z" />
              <circle cx="12" cy="13" r="3" />
              <path d="M9 8l1.5-2h3L15 8" />
            </svg>
          </div>
          <b>{t.upgrade.cameraTitle}</b>
        </div>
        <div className="ota-body">
          {camera?.present && camera.version ? (
            <>
              <p className="ota-status">{t.upgrade.cameraNow(camera.version)}</p>
              {camera.updateAvailable && camera.bundledVersion ? (
                <p className="sheet-hint">
                  {t.upgrade.cameraUpdate(camera.version, camera.bundledVersion)}
                </p>
              ) : null}
            </>
          ) : (
            <p className="sheet-hint">{t.upgrade.cameraAbsent}</p>
          )}
          {camera?.present && camera.bootloader === false ? (
            <p className="sheet-hint">{t.upgrade.cameraNoBootloader}</p>
          ) : null}
        </div>
        <div className="ota-target">
          {camera?.updateAvailable && camera.bundledPath ? (
            <div className="sheet-edit">
              <button
                type="button"
                disabled={busy || inFlight || !cameraReady}
                onClick={() => void installOnDevice(camera.bundledPath!, "py32")}
              >
                {camera.bundledVersion
                  ? t.upgrade.updateTo(camera.bundledVersion)
                  : t.upgrade.startCamera}
              </button>
            </div>
          ) : null}
          <div className="sheet-edit">
            <label className="file">
              {t.upgrade.pickCamera}
              <input
                type="file"
                accept=".bin"
                disabled={!cameraReady}
                onChange={(event) => pickFile("py32", event.target.files?.[0] ?? null)}
              />
            </label>
          </div>
          {cameraPack ? <p className="sheet-hint">{t.upgrade.selected(cameraPack.name)}</p> : null}
          {cameraImages.length > 0 && !finished
            ? cameraImages.map((image) => (
                <div key={image.path} className="sheet-edit">
                  <p className="sheet-hint">
                    {image.path.split("/").pop()} · {formatBytes(image.sizeBytes)}
                  </p>
                  <button
                    type="button"
                    disabled={!cameraReady}
                    onClick={() => void installOnDevice(image.path, "py32")}
                  >
                    {t.upgrade.installLocal}
                  </button>
                </div>
              ))
            : null}
          {finished || !cameraPack ? null : (
            <div className="ota-target-actions">
              <button
                type="button"
                className="primary"
                disabled={busy || inFlight || !cameraReady}
                onClick={() => startTarget("py32")}
              >
                {busy || inFlight ? t.upgrade.startBusy : t.upgrade.startCamera}
              </button>
            </div>
          )}
        </div>
      </SheetCard>
      {gateNote || notice ? (
        <Notice tone={gateNote ? "warn" : tone}>{gateNote ?? notice}</Notice>
      ) : null}
      {phase !== "idle" ? (
        <div className="ota-body">
          <p className={finished ? "ota-status is-done" : "ota-status"}>
            {phase === "uploading"
              ? t.upgrade.uploading(percent)
              : phase === "installing"
                ? t.upgrade.installingPct(percent)
                : doneTarget === "py32" || doneTarget === "samd21"
                  ? t.upgrade.updatedOk
                  : rebootHint ?? t.upgrade.waitReboot}
          </p>
          <div className="ota-meter" aria-hidden="true">
            <i style={{ width: `${percent}%` }} />
          </div>
        </div>
      ) : null}
      {finished && doneTarget !== "py32" && doneTarget !== "samd21" ? (
        <SheetCard title={t.upgrade.nextTitle}>
          <ol className="ota-steps">
            <li className="ota-step is-done">
              <span className="ota-step-index" aria-hidden="true">
                ✓
              </span>
              <div>
                <b className="ota-step-title">{t.upgrade.stepKeepPower}</b>
                <p className="ota-step-body">
                  {doneTarget === "wq" ? t.upgrade.waitNextWq : t.upgrade.waitNextBoard}
                </p>
              </div>
            </li>
            <li className={back ? "ota-step is-done" : "ota-step is-current"}>
              <span className="ota-step-index" aria-hidden="true">
                {back ? "✓" : "2"}
              </span>
              <div>
                <b className="ota-step-title">{t.upgrade.stepDontTouch}</b>
                <p className="ota-step-body">{t.upgrade.doNotRetry}</p>
              </div>
            </li>
            <li className={back ? "ota-step is-done" : "ota-step is-wait"}>
              <span className="ota-step-index" aria-hidden="true">
                {back ? "✓" : "3"}
              </span>
              <div>
                <b className="ota-step-title">
                  {back ? t.upgrade.stepBack : t.upgrade.stepWaitCheck}
                </b>
                <p className="ota-step-body">
                  {back ? t.upgrade.backOk : t.upgrade.waitThenCheck}
                </p>
              </div>
            </li>
          </ol>
        </SheetCard>
      ) : null}
      <div className="ota-actions">
        {finished && doneTarget !== "py32" && doneTarget !== "samd21" ? (
          back ? (
            <button type="button" className="primary" onClick={() => navigate("/")}>
              {t.upgrade.openStatus}
            </button>
          ) : (
            <button
              type="button"
              className="primary"
              disabled={checkingBack}
              onClick={() => {
                setCheckingBack(true);
                void run(async () => {
                  try {
                    if (await probeBack()) {
                      setBack(true);
                      return t.upgrade.backOk;
                    }
                    return t.upgrade.stillDown;
                  } finally {
                    setCheckingBack(false);
                  }
                });
              }}
            >
              {checkingBack ? t.upgrade.checkingBack : t.upgrade.checkBack}
            </button>
          )
        ) : null}
        {installId != null && inFlight ? (
          <button
            type="button"
            onClick={() => {
              // `ota.cancel` on a module install parks the SAMD21 in its
              // bootloader until the next successful install; make that a
              // deliberate choice rather than a one-click accident.
              if (doneTarget === "samd21") {
                setConfirmCancelModule(true);
                return;
              }
              void run(async () => {
                await cancelOta(host, installId);
                setInstallId(null);
                setPhase("idle");
                setPercent(0);
                setGateNote(null);
                return t.upgrade.cancelled;
              });
            }}
          >
            {t.upgrade.cancel}
          </button>
        ) : null}
      </div>
      {finished ? null : (
        <button type="button" className="ota-rollback" onClick={() => setConfirmRollback(true)}>
          {t.upgrade.rollback}
        </button>
      )}
      {confirmRollback ? (
        <ConfirmDialog
          title={t.upgrade.rollbackAsk}
          body={t.upgrade.rollbackBody}
          danger
          onCancel={() => setConfirmRollback(false)}
          onAccept={() => {
            setConfirmRollback(false);
            void run(async () => {
              await rollbackOta(host);
              return t.upgrade.rolledBack;
            });
          }}
        />
      ) : null}
      {confirmCancelModule ? (
        <ConfirmDialog
          title={t.upgrade.cancelModuleAsk}
          body={t.upgrade.cancelModuleBody}
          danger
          onCancel={() => setConfirmCancelModule(false)}
          onAccept={() => {
            setConfirmCancelModule(false);
            if (installId == null) return;
            void run(async () => {
              await cancelOta(host, installId);
              setInstallId(null);
              setPhase("idle");
              setPercent(0);
              setGateNote(null);
              return t.upgrade.cancelled;
            });
          }}
        />
      ) : null}
    </DeviceSettingFrame>
  );
}

function catalogFallback(cloud: CloudFirmware | null): string {
  return cloud?.resourceVer ?? "";
}

function asInstallId(raw: unknown): unknown {
  if (raw && typeof raw === "object" && "install_id" in raw) {
    return (raw as { install_id: unknown }).install_id;
  }
  return null;
}
