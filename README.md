# asterm

A lean, GPU-accelerated terminal in C for Wayland + Vulkan. It takes kitty's
good parts, has an agent-aware workspace in the style of herdr, and plays video inline
through hardware-decoding libmpv. ~4.5k lines, one binary, `key value` config.

## Build

    make            # needs: wayland, wayland-protocols, xkbcommon, vulkan, glslc,
    sudo make install  # freetype2, harfbuzz, fontconfig, libpng, libjpeg, zlib, mpv, egl

On Ubuntu/Debian, `./build-ubuntu.sh` installs the dependencies and builds
(`--install` also installs). It fetches a newer wayland-protocols if the
system one lacks the staging protocols asterm uses.

## Features

- **Rendering**: one Vulkan pipeline drawing instanced quads, a glyph atlas, and batched uploads.
  Frames are paced by `wl_surface.frame` and only drawn when something changed. Synchronized
  output (mode 2026) is supported.
- **Translucency**: `background_opacity` with a premultiplied-alpha swapchain (only the default
  background is see-through; colored cells, images and video stay solid), compositor blur
  through `ext-background-effect-v1`, an opaque region when fully solid, and live adjustment
  with the `opacity` action.
- **Config**: `key value` lines, `include FILE` (relative or `~/`; kitty theme files work
  as-is, unknown keys in includes are skipped), reload with ctrl+shift+f5 or `SIGUSR1`
  (`pkill -USR1 -x asterm`, same as kitty). The config and every included file are also
  watched (inotify), so a theme generator rewriting a palette file restyles asterm live.
- **Cursor**: kitty-style `cursor_trail` animation, eased blink, hollow unfocused cursor.
- **Fonts**: fontconfig, FreeType and HarfBuzz shaping (ligatures). Bold/italic faces are
  synthesized when missing. Per-codepoint fallback, color emoji, and pixel-exact box drawing,
  block, and powerline glyphs that asterm draws itself.
- **VT**: xterm-compatible parser, truecolor, styled and colored underlines, alt screen,
  scrollback, mouse (SGR), bracketed paste, focus events, OSC 4/7/8/9/10/11/12/52/99/777,
  kitty keyboard protocol (disambiguate).
- **Kitty graphics protocol**: direct, file, temp-file and shared-memory transmission;
  PNG/JPEG/RGB/RGBA; zlib; placements, z-index, deletes, and query.
  - Payloads are base64-decoded chunk by chunk.
  - Files and shm are mmapped and go straight to GPU staging.
  - Images are GPU textures that are never re-composited on the CPU.
- **Video**: `asterm play FILE|URL` plays inline at the cursor. The pipeline is
  VAAPI decode → mpv's GL renderer (headless EGL on the same GPU) → Vulkan-owned shared
  image (external memory and semaphores). Frames never touch the CPU.
  - Keys: space pause, q stop, ←/→ seek 5s, ↑/↓ seek 60s, m mute, +/- volume, [ ] speed.
- **Images**: `asterm icat IMG...`. PNG and JPEG go through kitty graphics; GIF, WebP and
  others go through mpv.
- **Workspace**: tabs, split panes (drag borders to resize), zoom, and directional focus.
- **Agents (herdr-style)**: each pane has an agent state: idle, working, blocked, done.
  - State comes from OSC 7501 (`printf '\e]7501;state=blocked:app=my-agent\e\\'`), from
    the socket API, or from built-in detection of claude/codex/aider/gemini/opencode/....
  - Tab dots and pane bars are colored by state.
  - Toasts appear, plus `notify_command` when the window is unfocused.
  - `ctrl+shift+a` jumps to the next agent that needs you.

## Control API

Each instance listens on `$XDG_RUNTIME_DIR/asterm/asterm-<pid>.sock`. Panes get
`ASTERM_SOCKET`, `ASTERM_PANE_ID` and `ASTERM_TAB_ID` in their environment. The protocol is
newline-delimited JSON, like herdr:

    {"id":"1","method":"pane.read","params":{"pane_id":2,"source":"recent","lines":50}}

The CLI wrapper:

    asterm ctl pane.list
    asterm ctl pane.split direction=right cmd='claude'
    asterm ctl pane.send_keys pane_id=2 keys=ctrl+c,enter
    asterm ctl agent.prompt pane_id=2 text='run the tests' wait.until=done wait.timeout_ms=600000
    asterm ctl agent.wait pane_id=2 until=blocked
    asterm ctl pane.report_agent state=working agent=claude message='editing files'
    asterm ctl events.subscribe          # streams pane.agent_status_changed, pane.created, ...
    asterm ctl notification.show title=Build body=done

Methods: `ping pane.list pane.get pane.read pane.send_text pane.send_keys pane.split
pane.close pane.focus pane.report_agent agent.list agent.wait agent.prompt tab.create
notification.show events.subscribe`.

Claude Code hook example (`~/.claude/settings.json`), reporting exact state instead of
relying on detection:

    {"hooks": {
      "UserPromptSubmit": [{"hooks": [{"type": "command", "command": "asterm ctl pane.report_agent state=working agent=claude >/dev/null"}]}],
      "Notification":     [{"hooks": [{"type": "command", "command": "asterm ctl pane.report_agent state=blocked agent=claude >/dev/null"}]}],
      "Stop":             [{"hooks": [{"type": "command", "command": "asterm ctl pane.report_agent state=done agent=claude >/dev/null"}]}]
    }}

## Default keys

| keys | action |
|---|---|
| ctrl+shift+c / v | copy / paste |
| ctrl+shift+t / q | new / close tab |
| ctrl+shift+←/→, ctrl+shift+1..9 | switch tab |
| ctrl+shift+enter / d / e | split auto / right / down |
| ctrl+shift+w | close pane |
| ctrl+shift+h/j/k/l | focus pane |
| ctrl+shift+z | zoom pane |
| ctrl+shift+a | next agent needing attention |
| shift+pgup/pgdn, ctrl+shift+↑/↓ | scrollback |
| ctrl+shift+= / - / backspace | font size |
| ctrl+shift+f5 | reload config |
| ctrl+shift+. / , | background opacity ±0.05 |
| ctrl+shift+n | new window |

## Limits

Wayland only. Text does not re-wrap on resize. No kitty animation frames.
