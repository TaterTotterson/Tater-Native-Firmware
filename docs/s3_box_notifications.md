# S3 Box notification receiver

S3 Box accepts the same Companion Display protocol version 1 notification
messages used by screen-capable Echo satellites. Awareness Core's **Displays**
destination can discover it and deliver alerts directly, including when a
satellite uses the Home Assistant bridge.

- UDP discovery: port `8930`, `tater.display.discover` / `tater.display.announce`.
- HTTP capabilities: `GET /v1/capabilities` on port `8930`.
- Alerts: `POST` or `PUT /v1/notifications`, with `source_id`, `event_id`, and a
  `title` or `description`. `ttl_ms` defaults to 90 seconds and is bounded to
  5 seconds–10 minutes, matching Echo notification expiry.
- Discovery reports the current device ID, name, room and firmware version,
  plus `notifications: 1`. S3 Box does not advertise Now Playing support.
- JPEG snapshots up to 1 MiB are decoded and fitted to the existing alert card.
  Unsupported or undecodable artwork falls back to the notification text.
  Request size and image allocations are bounded, and request/discovery tasks
  use PSRAM stacks. The service accepts local-network clients only.
- S3 Box reserves 16 network sockets so the two HTTP servers, discovery,
  controller connection and OTA downloads can coexist.

Alerts use the existing Awareness card and Face ID text layout. Voice, timer,
setup and OTA screens retain their existing priority. The controller display
feed remains supported for older notification senders.

The `display` status object reports receiver readiness, accepted notifications,
rendered images, image fallbacks, discovery replies and the last event ID.
It also reports HTTP connection/request/error counts and network socket usage.
