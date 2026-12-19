<!-- Moved verbatim from AGENTS.md on 2026-10-05 by lean-rules-docs-landing-latam -->

## PTZ CONTROL SURFACE

Two independent surfaces, both capability-gated:

**Native GObject properties (always available, no socket needed)**
Set `pan`, `tilt`, `zoom` via `g_object_set()` or `gst-launch-1.0 ... pan=N`. The `set-ptz` action signal drives all three in one call. These are the preferred interface for programmatic control from cerastream/CeraUI.

**Opt-in Unix-domain socket (default off)**
Set `control-socket=true` to enable. The socket accepts plain text commands: `PAN_TILT <pan> <tilt>`, `ZOOM <value>`, `GET_POSITION`, and `GET_CAPABILITIES`, one per connection, with or without a line ending. Routes through the same `ptz_set_pan/tilt/zoom` helpers as the native props — same clamping, same capability gate, same locking. A consumer must read the resolved `control-socket-path` property (or set an explicit path) after enabling the socket.

Clients are served one at a time. One that connects and sends nothing is dropped after one second, so the next client waits at most that long for it. Stop signals an eventfd that ends both the wait for a connection and the wait for a command, then joins the control thread before any descriptor is closed. A PTZ transfer already in progress is synchronous and still has to finish.

**Path ownership**
The configured path is a request for the next start. The bound path is recorded when bind succeeds and does not change until stop. The element never removes anything before binding. On stop, or when setup fails after bind, it removes only a socket whose device and inode match the one it bound, checked while the listener is still open so the inode number cannot have been reused. A disabled socket, a failed bind and a replaced path are left alone. If the node cannot be identified after bind, it stays too. This assumes a trusted parent directory: the check and the removal are two steps. See [properties](properties.md) for automatic names and explicit paths.

---

