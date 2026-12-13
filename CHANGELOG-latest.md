## Reticle 0.2.0: the polish update

**Smoother**
- The frame-time graph now always covers the last 4 seconds, whatever your frame rate. It used to cover 48 ms at 5,000 fps and 8 seconds at 30. Each column keeps its slowest frame, so stutters still show.
- The panel shrinks back after a spike instead of staying wide. Numbers no longer make it jitter in width.
- A timed benchmark now stops exactly on time instead of up to a second late.

**Lighter**
- The 1% and 0.1% lows are worked out without sorting every frame: about 10 times less work at high frame rates, and none of it holds up frame capture anymore.
- Small windows that can't be games (chat, Explorer, browsers…) are ignored right away: no trace session, no timer. Big windows are only watched in case they go fullscreen.
- After you leave a game, frame capture keeps running for 60 seconds (up from 20), so alt-tabbing back is instant.
- The overlay no longer asks Windows for the monitor list on every redraw.

**Fixes**
- Games are no longer named after window titles full of live numbers, like "Americas | larp 144 fps 6.9 ms/frame". Saved games with names like that are renamed from their exe.
- Home shows the running game's FPS even when Settings is the window in front.
- With automatic updates off, clicking **Install** now installs once the download is verified. It used to wait.
- On the Games page the buttons no longer cover the page description. On the Benchmarks page the buttons no longer overlap the graph. Descriptions next to switches aren't cut off with "…" anymore.
- `Reticle.exe --page <name>` opens Settings on a page.

Every release is now tested on a real Windows machine before it's published. The tests check frame capture, game detection, alt-tabbing out and back in, a benchmark recorded with the shortcut, the switch to the admin copy, and a screenshot of every Settings page.
