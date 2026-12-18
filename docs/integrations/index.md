# Integrations

Host-side clients use the same object and method API. Choose the transport
that fits the environment:

| Integration | Transport | Use it for |
| --- | --- | --- |
| [Python SDK](/integrations/python-sdk) | HTTP/WebSocket or on-device ubus | Scripts, tools, and tests |
| [BLE client](/integrations/ble-client) | Bluetooth Low Energy | Hosts without Wi-Fi or close-range control |
| [ROS 2](/integrations/ros2) | HTTP/WebSocket from a ROS 2 Jazzy workspace | Robotics and sensor pipelines (preview) |
| [MCP](/integrations/mcp) | HTTP from an MCP server | LLM and agent workflows (preview) |
| [Examples](/integrations/examples) | Python | Ready-to-run starting points |

All integrations use the same [API](/api/) object and method model.

The ROS 2 bridge and MCP server are previews in 0.1.0; their status and
pending validation work are listed on their pages and in the
[Roadmap](/project/roadmap).
