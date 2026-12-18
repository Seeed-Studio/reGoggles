import { useNavigate } from "react-router-dom";
import { useI18n } from "../i18n/useI18n";
import { linkKindOf } from "../model/board";
import type { BoardDevice } from "../store/useBoardStore";
import { useDeviceAuthStore } from "../store/useDeviceAuthStore";

function seenLabel(
  seen: BoardDevice["seen"],
  authed: boolean,
  t: ReturnType<typeof useI18n>["t"],
) {
  if (seen === "online") return authed ? t.devices.linked : t.devices.found;
  if (seen === "offline") return t.devices.missing;
  return t.devices.pending;
}

export function DeviceEntry({
  device,
  active,
  menuOpen,
  onSelect,
  onToggleMenu,
  onFactory,
  onRemove,
}: {
  device: BoardDevice;
  active: boolean;
  menuOpen: boolean;
  onSelect: () => void;
  onToggleMenu: () => void;
  onFactory: () => void;
  onRemove: () => void;
}) {
  const navigate = useNavigate();
  const { t } = useI18n();
  const found = device.seen === "online";
  const authed = useDeviceAuthStore((state) => Boolean(state.sessions[device.host]));
  const kind = linkKindOf(device.host) === "direct" ? t.devices.direct : t.devices.lan;
  const open = (path: string) => {
    onSelect();
    navigate(path);
  };

  return (
    <div className="web-device-entry" onClick={(event) => event.stopPropagation()}>
      <button
        type="button"
        className={active ? "web-side-device is-active" : "web-side-device"}
        onClick={onSelect}
      >
        <img src="/goggles/regoggles-oblique.png" alt="" />
        <span>
          <strong>{device.name}</strong>
          <small>
            <b className={found ? "is-found" : "is-missing"}>
              {seenLabel(device.seen, authed, t)}
            </b>
            {` · ${kind} · ${device.host}`}
          </small>
        </span>
      </button>
      <button
        type="button"
        className={menuOpen ? "web-device-edit is-open" : "web-device-edit"}
        aria-label={authed ? t.deviceMenu.edit : t.devices.editLocked}
        title={authed ? t.deviceMenu.edit : t.devices.editLocked}
        aria-expanded={menuOpen}
        onClick={(event) => {
          event.stopPropagation();
          if (!authed) {
            onSelect();
            return;
          }
          onToggleMenu();
        }}
      >
        <svg viewBox="0 0 24 24" aria-hidden="true">
          <path d="m4 20 4.5-1 11-11a2.1 2.1 0 0 0-3-3l-11 11L4 20Z" />
          <path d="m14.5 6.5 3 3" />
        </svg>
      </button>
      {authed && menuOpen ? (
        <div className="web-device-menu" role="menu">
          <button type="button" onClick={() => open("/device/info")}>
            {t.deviceMenu.info}
          </button>
          <button type="button" onClick={() => open("/device/wifi")}>
            {t.deviceMenu.wifi}
          </button>
          <button type="button" onClick={() => open("/device/capture")}>
            {t.deviceMenu.capture}
          </button>
          <button type="button" onClick={() => open("/device/camera")}>
            {t.deviceMenu.camera}
          </button>
          <button type="button" onClick={() => open("/device/modules")}>
            {t.deviceMenu.modules}
          </button>
          <button type="button" onClick={() => open("/upgrade")}>
            {t.deviceMenu.firmware}
          </button>
          <button type="button" onClick={() => open("/device/logs")}>
            {t.nav.logs}
          </button>
          <button type="button" className="is-danger" onClick={onFactory}>
            {t.deviceMenu.factory}
          </button>
          <button type="button" className="is-danger" onClick={onRemove}>
            {t.deviceMenu.remove}
          </button>
        </div>
      ) : null}
    </div>
  );
}
