"""First boot / factory reset: the image's default root password is in
force until it is changed. sysd keeps the fact on the UDISK marker file
(absent = must change); until then the gateway lets only FIRST_BOOT_ALLOW
through on the network (HTTP) side. The BLE pipe is not gated: the paired,
encrypted link is the credential there (owner decision 2026-12-02)."""
from __future__ import annotations

import os

PW_SET_MARKER = os.environ.get("RG_PWSET", "/mnt/UDISK/.password-set")

# (object, method) pairs a client may call while the default password
# is still in force
FIRST_BOOT_ALLOW = {
    ("regoggles.auth", "auth.login"),
    ("regoggles.auth", "auth.logout"),
    ("regoggles.auth", "auth.check"),
    ("regoggles.auth", "auth.password.set"),
    ("regoggles.auth", "auth.password.restore"),
    ("regoggles.system", "sys.info"),
    ("regoggles.api", "api.manifest"),
}


def must_change_password() -> bool:
    """True while nobody has changed the default password on this device."""
    return not os.path.exists(PW_SET_MARKER)
