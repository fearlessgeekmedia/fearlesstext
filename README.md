# FearlessText (`ft`)

A tiny, modal, graphical text editor in C with Helix-style keybindings.
One source file. Only X11 and Xft. No toolkit, no Electron, no Rust.

## Build (FreeBSD / GhostBSD)

```
make
```

Needs the X11 and Xft headers and libs (ports `libX11` and `libXft`).

## Build (Linux)

You need the X11 and Xft dev files, plus `pkg-config`.
Then run `make`.

| System | Install command |
|---|---|---|
| Debian / Ubuntu | `sudo apt install libx11-dev libxft-dev pkg-config` |
| Fedora | `sudo dnf install libX11-devel libXft-devel pkgconf` |
| Arch | `sudo pacman -S libx11 libxft pkgconf` |
| Void | `sudo xbps-install libX11-devel libXft-devel pkg-config` |
| openSUSE | `sudo zypper install libX11-devel libXft-devel pkgconf` |
| Alpine | `sudo apk add libx11-dev libxft-dev pkgconf build-base linux-headers freetype-dev` |
| Chimera | `sudo apk add libX11-devel libXft-devel pkgconf` |

## Run

```
./ft [file...]
./ft --help
./ft --version
```

Give more than one file to open one buffer per file.

## Modes

- NORMAL: move and act. This is the start mode.
- INSERT: type text. Enter with `i a I A o O`, leave with `Esc`.
- SELECT: act on a marked range. Toggle with `v`, whole line with `x`.

## Keys (NORMAL and SELECT)

Move: `h j k l`, word `w W e E b B`, line `0 ^ $`,
file `gg ge G`, find `f F t T` then `; ,`,
search `/` then `n N`, count prefix like `3j`.

Select: `v` select, `x` line, `X` to line bounds,
`%` whole file, `mm` match bracket.

Edit: `d` delete, `c` change, `y` yank, `Y` yank line,
`C` copy line/selection below, `R` replace with yanked,
`p P` paste, `r` replace one char, `u` undo, `U` redo,
`J` join, `> <` indent, `~` case.

File: `:w`, `:w file`, `:q`, `:q!`, `:wq`, `:e file`,
`:12` go to line 12. `:e` opens the file in a new
buffer, or jumps to it when already open. Paths
starting with `~/` grow to your home dir.
`:q` quits when no buffer
shows changes still to write; `:q!` always quits.
Buffers: `:bn` next, `:bp` previous. With more than
one buffer a tab bar shows each file (`+` means
changed) - click a tab or use `:bn` / `:bp` to switch.
Line numbers show by default;
use `:set nonumber` to hide them, `:set number` to show them.
`Ctrl-S` saves, `Ctrl-R` redoes.
Mouse click moves the cursor, wheel scrolls.
