<!-- Moved verbatim from AGENTS.md on 2026-10-05 by lean-rules-docs-landing-latam -->

## PTZ CONTROL SURFACE

Two independent surfaces, both capability-gated:

**Native GObject properties (always available, no socket needed)**
Set `pan`, `tilt`, `zoom` via `g_object_set()` while playing. Properties set before the camera opens, including on a `gst-launch-1.0` command line, are ignored. The `set-ptz` action signal drives all three in one call. These are the preferred interface for programmatic control from cerastream/CeraUI.

**Opt-in Unix-domain socket (default off)**
Set `control-socket=true` to enable. The socket accepts plain text commands: `PAN_TILT <pan> <tilt>`, `ZOOM <value>`, `GET_POSITION`, and `GET_CAPABILITIES`, one per connection, with or without a line ending. Routes through the same `ptz_set_pan/tilt/zoom` helpers as the native props — same clamping, same capability gate, same locking. A consumer must read the resolved `control-socket-path` property (or set an explicit path) after enabling the socket.

Clients are served one at a time. One that connects and sends nothing is dropped after one second, so the next client waits at most that long for it. Stop signals an eventfd that ends both the wait for a connection and the wait for a command, then joins the control thread before any descriptor is closed. A PTZ transfer already in progress is synchronous and still has to finish.

**Failed movements**
A failed pan, tilt or zoom write is a control problem, not a capture problem. The element logs a warning that names the axis and the libuvc error, and posts nothing on the bus, so the stream runs on. The caller sees it this way:

- `set-ptz` returns `FALSE`.
- The socket answers `ERROR: pan/tilt transfer failed` or `ERROR: zoom transfer failed`.
- The property keeps reading the last position the camera reported or accepted.

A failure of the capture itself (opening, negotiating, starting the stream, a disconnect) still posts its bus error.

**One camera, one set of answers**
Ranges and positions belong to one open handle. Start asks for them right away. A reconnect or a port reset drops them, because the camera may have moved or may be another one, and the first command for a control asks the new handle again. Pictures never wait for that. `GET_POSITION` and `GET_CAPABILITIES` ask too, and answer `ERROR: ...` if the camera does not.

Pan and tilt are one UVC control, so moving one sends the other back where the camera has it. If that position cannot be read, neither is sent, and the next command asks again. An empty answer, which libuvc reports as success, counts as unread. So does an answer that arrives after the handle was taken away: the command is reported as failed. Zoom only needs its range. A range request the camera refuses means it has no such control, until the next open. Any other failure is no answer, and the next command repeats the question.

Reading a property never talks to the camera. After a rejoin it shows the previous position until the first command or question.

**Locking**
`control_mutex` is held while one axis is moved, including its transfers, and is always taken first. `PAN_TILT` and `set-ptz` take it once per axis, so another client can get in between. The PTZ state, including `ptz_devh`, the handle commands may use, is only read and written under `GST_OBJECT_LOCK`, which is never held across a transfer or a log call. Before a handle is closed, `ptz_devh` is cleared and `control_mutex` taken once. A command looks `ptz_devh` up for every transfer, so a reopen waits for at most the one that is running. Stop joins the socket thread and takes `control_mutex` before that, so it waits for the running socket command or axis. A transfer is synchronous and cannot be cancelled. A port reset clears `ptz_devh` without waiting, since the reset may be what ends a stuck transfer. If the reset fails, the capture ends with its disconnect error and commands stay off until the next start. Commands must never use `uvc_devh`: it belongs to the capture.

**Path ownership**
The configured path is a request for the next start. The bound path is recorded when bind succeeds and does not change until stop. The element never removes anything before binding. On stop, or when setup fails after bind, it removes only a socket whose device and inode match the one it bound, checked while the listener is still open so the inode number cannot have been reused. A disabled socket, a failed bind and a replaced path are left alone. If the node cannot be identified after bind, it stays too. This assumes a trusted parent directory: the check and the removal are two steps. See [properties](properties.md) for automatic names and explicit paths.

---

