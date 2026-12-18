"""One table: ubus wire status -> REST error name + HTTP status code.

The IDL error names (docs/api/index.md) sit one level above the
wire; ubus has no BUSY/STATE statuses, so IDL E_BUSY/E_STATE surface on the
wire as INVALID_ARGUMENT with a distinguishing message (the mocks and the C
services agree on this). REST reports the wire truth plus the service message
— nothing is sniffed from prose.
"""
from __future__ import annotations

from regoggles.ubus_wire import (
    UBUS_STATUS_CONNECTION_FAILED,
    UBUS_STATUS_INVALID_ARGUMENT,
    UBUS_STATUS_INVALID_COMMAND,
    UBUS_STATUS_METHOD_NOT_FOUND,
    UBUS_STATUS_NOT_FOUND,
    UBUS_STATUS_NOT_SUPPORTED,
    UBUS_STATUS_NO_DATA,
    UBUS_STATUS_PERMISSION_DENIED,
    UBUS_STATUS_TIMEOUT,
    UBUS_STATUS_UNKNOWN_ERROR,
)

# ubus status -> (IDL-style REST error name, HTTP status)
STATUS_TO_REST = {
    UBUS_STATUS_INVALID_COMMAND: ("E_INVAL", 400),
    UBUS_STATUS_INVALID_ARGUMENT: ("E_INVAL", 400),
    UBUS_STATUS_METHOD_NOT_FOUND: ("E_NOENT", 404),
    UBUS_STATUS_NOT_FOUND: ("E_NOENT", 404),
    UBUS_STATUS_NO_DATA: ("E_STATE", 409),
    UBUS_STATUS_PERMISSION_DENIED: ("E_PERM", 403),
    UBUS_STATUS_TIMEOUT: ("E_TIMEOUT", 504),
    UBUS_STATUS_NOT_SUPPORTED: ("E_NOT_SUPPORTED", 501),
    UBUS_STATUS_UNKNOWN_ERROR: ("E_INTERNAL", 500),
    UBUS_STATUS_CONNECTION_FAILED: ("E_UNAVAILABLE", 502),
}


def rest_error(status: int) -> tuple[str, int]:
    """Map a ubus status to (REST error name, HTTP code).

    Unknown statuses (future ubus) degrade to E_INTERNAL/500 rather than
    crashing the gateway — the raw int still travels in the body.
    """
    return STATUS_TO_REST.get(status, ("E_INTERNAL", 500))
