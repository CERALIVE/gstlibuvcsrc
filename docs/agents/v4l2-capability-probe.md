## USB capture does not probe V4L2

The ordinal-based `VIDIOC_TRY_FMT` diagnostic was removed. The kernel numbers
`/dev/videoN` independently of libuvc list order, so the diagnostic could open
a different camera. Its result did not affect capture or negotiation.

