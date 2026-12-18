import { useEffect, useState, type FormEvent } from "react";
import { useNavigate } from "react-router-dom";
import { useI18n } from "../i18n/useI18n";
import { useBoardStore } from "../store/useBoardStore";
import { useDeviceAuthStore } from "../store/useDeviceAuthStore";

export function DeviceLoginDialog({
  open,
  onClose,
  onAddDevice,
}: {
  open: boolean;
  onClose: () => void;
  onAddDevice?: () => void;
}) {
  const { t } = useI18n();
  const navigate = useNavigate();
  const host = useBoardStore((state) => state.host);
  const devices = useBoardStore((state) => state.devices);
  const login = useDeviceAuthStore((state) => state.login);
  const finishFirstPassword = useDeviceAuthStore((state) => state.finishFirstPassword);
  const busy = useDeviceAuthStore((state) => state.busy);
  const error = useDeviceAuthStore((state) => state.error);
  const mustChange = useDeviceAuthStore((state) => state.mustChange);
  const clearError = useDeviceAuthStore((state) => state.clearError);
  const device = devices.find((item) => item.host === host);
  const [username, setUsername] = useState("root");
  const [password, setPassword] = useState("");
  const [nextPassword, setNextPassword] = useState("");
  const [again, setAgain] = useState("");
  const [showPassword, setShowPassword] = useState(false);

  useEffect(() => {
    setUsername("root");
    setPassword("");
    setNextPassword("");
    setAgain("");
    setShowPassword(false);
    clearError();
  }, [host, open, clearError]);

  useEffect(() => {
    if (!mustChange) return;
    setNextPassword("");
    setAgain("");
    setShowPassword(false);
  }, [mustChange]);

  useEffect(() => {
    if (!open) return;
    const onKey = (event: KeyboardEvent) => {
      if (event.key === "Escape" && !busy && !mustChange) onClose();
    };
    document.addEventListener("keydown", onKey);
    return () => document.removeEventListener("keydown", onKey);
  }, [open, busy, mustChange, onClose]);

  if (!open) return null;

  const submit = (event: FormEvent) => {
    event.preventDefault();
    // The session goes live before login resolves, so the old route would show first.
    navigate("/", { replace: true });
    if (mustChange) {
      void finishFirstPassword(host, nextPassword, again);
      return;
    }
    void login(host, username, password);
  };

  const errorText =
    error === "empty"
      ? t.login.required
      : error === "denied"
        ? t.login.denied
        : error === "unreachable"
          ? t.login.unreachable
          : error === "mismatch"
            ? t.login.firstMismatch
            : error === "short"
              ? t.login.firstShort
              : error === "same"
                ? t.login.firstSame
                : null;

  return (
    <div className="add-layer device-login-layer web-device-access-layer">
      <form
        className="add-dialog device-login-dialog web-device-access-dialog"
        role="dialog"
        aria-modal="true"
        aria-labelledby="device-login-title"
        onSubmit={submit}
      >
        <h2 id="device-login-title">{mustChange ? t.login.firstTitle : t.login.unlock}</h2>
        <p className="device-login-host">{device?.name ?? "reGoggles"}</p>
        {mustChange ? <p>{t.login.firstBody}</p> : null}
        {mustChange ? (
          <>
            <label htmlFor="device-login-new">
              {t.login.firstNew}
              <span className="device-login-password">
                <input
                  id="device-login-new"
                  name="new-password"
                  type={showPassword ? "text" : "password"}
                  autoComplete="new-password"
                  autoFocus
                  value={nextPassword}
                  onChange={(event) => {
                    setNextPassword(event.target.value);
                    if (error) clearError();
                  }}
                />
                <button
                  type="button"
                  className="device-login-toggle"
                  onClick={() => setShowPassword((current) => !current)}
                  aria-label={showPassword ? t.login.hidePassword : t.login.showPassword}
                >
                  {showPassword ? (
                    <svg viewBox="0 0 24 24" aria-hidden="true">
                      <path d="M3 3l18 18" />
                      <path d="M10.6 10.6a2 2 0 0 0 2.8 2.8" />
                      <path d="M9.9 5.2A10.8 10.8 0 0 1 12 5c5 0 9.3 3.1 11 7.5a12 12 0 0 1-4.2 4.8" />
                      <path d="M6.7 6.7A12 12 0 0 0 1 12.5C2.7 16.9 7 20 12 20a10.6 10.8 0 0 0 4.1-.8" />
                    </svg>
                  ) : (
                    <svg viewBox="0 0 24 24" aria-hidden="true">
                      <path d="M2 12.5C3.7 8.1 7.9 5 12 5s8.3 3.1 10 7.5c-1.7 4.4-5.9 7.5-10 7.5S3.7 16.9 2 12.5Z" />
                      <circle cx="12" cy="12.5" r="3" />
                    </svg>
                  )}
                </button>
              </span>
            </label>
            <label htmlFor="device-login-again">
              {t.login.firstAgain}
              <input
                id="device-login-again"
                name="new-password-again"
                type={showPassword ? "text" : "password"}
                autoComplete="new-password"
                value={again}
                onChange={(event) => {
                  setAgain(event.target.value);
                  if (error) clearError();
                }}
              />
            </label>
          </>
        ) : (
          <>
            <label htmlFor="device-login-user">
              {t.login.username}
              <input
                id="device-login-user"
                name="username"
                autoComplete="username"
                autoFocus
                spellCheck={false}
                value={username}
                onChange={(event) => {
                  setUsername(event.target.value);
                  if (error) clearError();
                }}
              />
            </label>
            <label htmlFor="device-login-password">
              {t.login.password}
              <span className="device-login-password">
                <input
                  id="device-login-password"
                  name="password"
                  type={showPassword ? "text" : "password"}
                  autoComplete="current-password"
                  value={password}
                  onChange={(event) => {
                    setPassword(event.target.value);
                    if (error) clearError();
                  }}
                />
                <button
                  type="button"
                  className="device-login-toggle"
                  onClick={() => setShowPassword((current) => !current)}
                  aria-label={showPassword ? t.login.hidePassword : t.login.showPassword}
                >
                  {showPassword ? (
                    <svg viewBox="0 0 24 24" aria-hidden="true">
                      <path d="M3 3l18 18" />
                      <path d="M10.6 10.6a2 2 0 0 0 2.8 2.8" />
                      <path d="M9.9 5.2A10.8 10.8 0 0 1 12 5c5 0 9.3 3.1 11 7.5a12 12 0 0 1-4.2 4.8" />
                      <path d="M6.7 6.7A12 12 0 0 0 1 12.5C2.7 16.9 7 20 12 20a10.6 10.8 0 0 0 4.1-.8" />
                    </svg>
                  ) : (
                    <svg viewBox="0 0 24 24" aria-hidden="true">
                      <path d="M2 12.5C3.7 8.1 7.9 5 12 5s8.3 3.1 10 7.5c-1.7 4.4-5.9 7.5-10 7.5S3.7 16.9 2 12.5Z" />
                      <circle cx="12" cy="12.5" r="3" />
                    </svg>
                  )}
                </button>
              </span>
            </label>
          </>
        )}
        <p className="device-login-error" role="alert">
          {errorText ?? ""}
        </p>
        {mustChange || !onAddDevice ? null : (
          <button type="button" className="device-login-add" onClick={onAddDevice} disabled={busy}>
            {t.devices.add}
          </button>
        )}
        <div className="confirm-actions">
          {mustChange ? null : (
            <button type="button" onClick={onClose} disabled={busy}>
              {t.settings.cancel}
            </button>
          )}
          <button className="primary" type="submit" disabled={busy}>
            {busy ? t.login.signing : mustChange ? t.login.firstSubmit : t.login.submit}
          </button>
        </div>
      </form>
    </div>
  );
}
