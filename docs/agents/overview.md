<!-- Moved verbatim from AGENTS.md on 2026-10-05 by lean-rules-docs-landing-latam -->

# gstlibuvcsrc

Portable userspace libuvc GStreamer source for UVC H.264 **and** H.265. Capture
works independently of kernel version and platform; it is not RK3588-bound.
It requires GStreamer/core and base ≥1.14, libuvc and libusb, USB access and a
device exposing supported formats. No claim that every camera/mode is qualified.
Developed by UnlimitedIRL; forked/maintained under CeraLive.

> **Security:** The required CeraLive libuvc fork includes the CVE-2026-1991 descriptor checks from `eae7f49`.

Canonical factory: `libuvcsrc`. `libuvch264src` and `libuvch26xsrc` are retained
aliases of the same GType. Internal source paths, plugin identity and the single
`libgstlibuvch264src.so`, libuvc SONAMEs, cache keys and socket paths stay stable.

---

