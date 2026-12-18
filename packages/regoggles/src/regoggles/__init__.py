"""regoggles — Python SDK for the reGoggles V881 platform.

Wraps ubus ``regoggles.*`` objects into a Python API. See ``docs/api/``
for the full control-plane contract.

Two transports:
  - on-device  : direct ubus unix socket (sub-ms)
  - off-device : HTTP /v1/call + WebSocket /v1/events over Wi-Fi
                 (Client(host=...).login(user, password) first)

On the host (no device), pass ``transport=MockTransport()`` for unit tests.
"""
from .client import Client, MockTransport, Namespace

__version__ = "0.1.0"
__all__ = ["Client", "MockTransport", "Namespace"]
