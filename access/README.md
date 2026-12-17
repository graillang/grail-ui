# Grail UI access

Optional Linux x86-64 read-only accessibility tree. This package uses GLib
2.74+ and the system loader. Its only verified adapter ABI is
[AccessKit C 0.24.0](https://github.com/AccessKit/accesskit-c).
Build a trusted copy, for example:

```sh
git clone --revision=ce2ce6f463609c61b96f4b35bb7d85b609c15f1c \
  https://github.com/AccessKit/accesskit-c.git accesskit-c
(cd accesskit-c && cargo build --locked --release)
export GRAIL_ACCESSKIT="$PWD/accesskit-c/target/release/libaccesskit.so"
```

Only pass a trusted absolute library path to `ui_access::open`: loading it
executes native code before symbol checks. No automatic library search.
Calls from the host belong on one UI thread. Keep one bridge per long-lived
window. Call `requested()` during the event pump and schedule a frame when
it returns true. On each frame (including keyboard focus changes), call
`begin(title, window_focused)`. If it returns true, describe visible nodes
in traversal order with `item(role, label, value, focused, x, y, w, h)`
(window-local physical pixels), then `finish()`. Static text uses `label`.
Only expose data intended for local assistive technology. Call `close()`
before teardown. The loader handle and four bytes per bridge stay alive
for asynchronous activation callbacks until process exit.

The flat tree reports roles, names and keyboard focus through AT-SPI.
Node identities track visible slots, not document IDs. It does not expose
text ranges, synthesized actions or global screen coordinates. Test with
`grail test`; the optional `GRAIL_ACCESSKIT` path exercises adapter creation.
`GRAIL_EXPECT_ACCESS=1` additionally requires an enabled accessibility bus
and activation within two seconds when the path is supplied.
