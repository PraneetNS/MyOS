# Apps on MyOS

> **Verified against:** v0.10.0-103-gd0d5244 (d0d5244)

## What can run

| Kind | How it appears |
|:---|:---|
| Linux x86-64 program, static or linked with musl (C, C++, Go, Rust) | In a terminal window |
| Script starting with `#!`, for example `#!/bin/python3` or `#!/bin/ash` | In a terminal window |
| Program built with `tools/myos-gcc` and `kit.h` or `ui.h` | Its own window |
| Signed `mpkg` package | A command, installed from App Center |

Not supported: programs that need glibc, X11, Wayland, GTK, Qt or a GPU, so ordinary Linux desktop programs and browsers do not run. Windows and macOS programs do not run. [linux_compat.md](linux_compat.md) lists the supported system calls.

## Add an app

From the host, while MyOS is shut down:
```bash
tools/add_app.sh ./myprogram --name "My App" [--window] [--network] [--folder /home/docs] [--glyph M] [--color "#4F6BED"]
```
Inside MyOS, use App Center, "Add as app" in Files, or:
```
appctl install /home/myprogram --name "My App"
appctl list | info <id> | open <id> | remove <id>
```

## Manifest

Each app is one text file, `/usr/share/apps/<id>.app` for the system or `/home/apps/<id>.app` for yours. The id uses `a-z`, `0-9` and `-`.

| Key | Meaning |
|:---|:---|
| `name`, `exec` | Required. `exec` is an absolute path, then arguments separated by spaces |
| `about`, `category` | Text for the launcher and its search |
| `glyph`, `color` | Icon: one character on a color such as `#4F6BED` |
| `terminal=yes` | Open in a terminal window |
| `folder=/home/docs` | The folder it may change, in place of its own. Must be inside `/home` and outside `/home/apps` |
| `network=yes` | Allow direct network connections |

## Permissions

Apps you add run as a confined kernel agent. The kernel lets such an app:
- read system programs and libraries (`/bin`, `/lib`, `/usr`, `/share`), `/dev` and `/proc`
- read and change one folder: `/home/apps/<id>`, or the one in `folder`
- open windows, and use the network only with `network=yes`

It cannot read your other files or `/etc`, signal other programs, or draw windows without the system frame. Its title bar always says "(sandboxed)". `/proc` includes the names of running processes.

`appctl trust <id>` removes the sandbox. The list of trusted apps is in `/etc/myos/trusted-apps`, outside `/home`, so neither an app nor an assistant that may edit `/home` can trust itself. Apps in `/usr/share/apps` are part of the system and are trusted.

## Write an app with a window

[`examples/hello-app/hello.c`](../examples/hello-app/hello.c) is a complete app in 30 lines. `kit.h` documents the controls: text, buttons, switches, inputs, scrolling, cards and meters. Each control is also published in the accessibility tree, so agents with `CAP_WINDOW_OBSERVE` and `CAP_WINDOW_ACT` can use your app.

## The desktop itself

`startdesktop` runs the window manager (`wm`) and the shell (`desktop`), and restarts the shell if it stops. Open apps survive that.

| Keys | Action |
|:---|:---|
| Super | Launcher. Type to search, Enter opens the first match or asks the assistant |
| Super+Space | Assistant |
| Alt+Tab, Alt+F4 | Switch windows, close the window |
| Ctrl+Alt+Esc | Pause or resume all agents |

`tools/test_desktop.py` tests all of this in two VMs with real mouse and keyboard input. It is session 32 of `tools/test_boot.sh`.
