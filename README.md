# DoRun

A lightweight Windows launcher for fast keyboard-driven app launching, custom commands, hotkeys, startup tasks, and scheduled jobs.

## GitHub description

Fast Windows launcher with indexed apps, custom commands, hotkeys, startup tasks, cron-style scheduling, and usage-based ranking.

## What it does

`DoRun` is a native Win32 launcher for Windows. It indexes executables and shortcuts, lets you define your own commands, and opens a compact launcher window from a global hotkey.

Main capabilities:

- Global launcher hotkey with fallback from `RegisterHotKey` to a keyboard hook when needed.
- Indexed app search from configured directories.
- Optional alias import from an [aliasc](https://github.com/dodorz/aliasc) source (`ALIASES`).
- Optional import of the [scoopx](https://github.com/dodorz/scoopx) cache (`SCOOPX`): packages that were run with `scoopx` but never installed are searchable and launchable.
- Custom commands from `Command.conf`.
- Built-in slash commands such as `/reload`, `/kill`, `/config`, and `/cmdconfig`.
- Optional launcher-scoped hotkey to copy the selected command line to the clipboard.
- Ditto-like clipboard history: one hotkey steps through recent clipboard text, rich text, images, and files and pastes the selection, with a floating list window (`/clipboard`) for browsing.
- Managed hotkeys that launch specific commands directly.
- `STARTUP` tasks that run when DoRun starts in startup mode.
- Named groups that run via `DoRun.exe -run <group>` (e.g. `-run work`).
- `CRON` tasks for scheduled launches.
- One-off `/at` tasks ("run this once at 14:30") with an `/atq` queue view and `/at -d` cancellation.
- Optional keep-alive (`keep_alive` in a command property block) that restarts an item after it exits.
- Usage history stored in SQLite with ranking, decay, pruning, recency, and optional fuzzy matching.
- Live config reload support for `DoRun.yaml` and `Command.conf`, with an optional periodic forced reload.

## Built-in commands

### Search-box slash commands

Type these in the launcher search box and press Enter:

| Command | Description |
|---|---|
| `/quit` | Exit DoRun |
| `/reload` | Reload both config files |
| `/kill <name>` | Terminate a process by image name |
| `/view <path>` | Open file with `VIEWER` (falls back to `EDITOR`, then shell) |
| `/reboot` | Restart the computer |
| `/poweroff` | Shut down the computer |
| `/hibernate` | Suspend to disk |
| `/standby` | Sleep |
| `/config` | Open `DoRun.yaml` with `EDITOR` |
| `/cmdconfig` | Open `Command.conf` with `EDITOR` |
| `/clipboard` | Open the clipboard history window |
| `/at <time> <command>` | Schedule a one-off task |
| `/atq` | Show the one-off task queue |
| `/at -d <id>` | Cancel a one-off task |

### One-off tasks (`/at`)

`/at` is a small `at`-style scheduler: it runs one command once, at a time
you name, and then forgets it. The queue lives in
`%LOCALAPPDATA%\DoRun\at-tasks.txt`, so a task survives a DoRun restart; the
command itself only runs while DoRun is running.

```text
/at <time> [--] <command>
/atq
/at -d <id>
```

Accepted time formats:

| Form | Example | Meaning |
|---|---|---|
| `HH:MM` | `/at 14:30 notepad.exe` | today at 14:30, or tomorrow if 14:30 already passed |
| `YYYY-MM-DD` | `/at 2030-01-02 backup.cmd` | midnight (00:00) on that date |
| `HH:MM YYYY-MM-DD` | `/at 14:30 2030-01-02 backup.cmd` | that date at that time (the date and time may also be typed in the opposite order) |
| `now + N unit` | `/at now + 2 hours notepad.exe` | relative to now; `minutes`, `hours`, `days`, `weeks`, or the short forms `m`, `h`, `d`, `w` (also fused, e.g. `2h`) |
| `noon` / `midnight` / `teatime` | `/at noon notepad.exe` | 12:00 / 00:00 / 16:00, tomorrow if already past |
| `tomorrow` | `/at tomorrow notepad.exe` | the same clock time tomorrow; a time may follow it (`tomorrow 9:00`) |

Details:

- The command is everything after the time, taken verbatim (quotes are kept).
  Use a standalone `--` to make the split explicit when the command itself
  starts like a date or a clock time, e.g.
  `/at 14:30 -- 2025-01-01-report.exe`.
- The command launches exactly like any other DoRun command, i.e. through
  `CreateProcess` with a `ShellExecute` fallback. A shell built-in therefore
  needs `cmd /d /c`, e.g. `/at 09:00 cmd /d /c "dir > C:\log.txt"`.
- A time that already passed today is read as "the same time tomorrow".
  An explicit date that is in the past is rejected instead.
- `/atq` lists the queued tasks (each row shows its id, due time, and
  command); `/at -d 3` cancels task `3`. `/at -l` is an alias for `/atq`.
- DoRun schedules with the local wall clock, so "tomorrow at 09:00" stays
  09:00 across a daylight-saving change.

### Copying a command line

While the launcher is open, a configurable hotkey copies the command line of the currently selected result to the clipboard (runtime variables such as `${CMD}` and `${CWD}` are expanded, and alias arguments typed after the alias name in the search box are kept). The status line briefly shows what was copied.

```yaml
# The hotkey syntax is shared by every hotkey, including HOTKEY (see "Hotkeys"
# under DoRun.yaml): ^ = Ctrl, ! = Alt, + = Shift, @ = Win.
# Defaults to `^+c` when unset. Set to '' / 0 / none to disable.
COPY_COMMAND_HOTKEY: '^+c'
```

The hotkey is handled only while the launcher window is focused, so it does not take a system-wide shortcut away from other applications.

### Clipboard history

DoRun can keep a Ditto-like clipboard history of **text, rich text (RTF), images, and files**. While it is running, every new clipboard payload is appended to the history (newest first), including payloads copied by DoRun itself.

Each entry records the representations that the source application put on the clipboard:

| Kind | Captured as | Restored as |
|---|---|---|
| Text | `CF_UNICODETEXT` | `CF_UNICODETEXT` |
| Rich text | `CF_UNICODETEXT` plus the registered `Rich Text Format` (RTF) blob | both formats, so WordPad/Word keep formatting and text-only targets still work |
| Image | `CF_DIBV5`, falling back to `CF_DIB` | the same identifier it was captured with |
| Files | `CF_HDROP` with up to 200 paths | `CF_HDROP` (+ `Preferred DropEffect` = copy) and the path list as text |

A copy that provides several kinds is stored as one entry with the most specific kind: files beat images and text (Explorer also puts the file names on the clipboard as text when you copy files), and images beat text (Paint and Snipping Tool copy a bitmap plus a fallback text).

Press the clipboard hotkey at any time to open a small floating window with the history:

```yaml
CLIPBOARD_HISTORY_ENABLED: true     # master switch for the feature
CLIPBOARD_HOTKEY: '^`'              # same hotkey syntax, default is Ctrl+`
CLIPBOARD_HISTORY_MAX_ROWS: 500     # how many entries to keep
CLIPBOARD_VISIBLE_ITEM_COUNT: 12    # rows visible in the popup

# What to capture. Turn off the kinds you never paste.
CLIPBOARD_CAPTURE_TEXT: true
CLIPBOARD_CAPTURE_RICH_TEXT: true
CLIPBOARD_CAPTURE_IMAGES: true
CLIPBOARD_CAPTURE_FILES: true

# Copy rich text back as plain text only (no RTF format on the clipboard).
CLIPBOARD_RICH_TEXT_AS_PLAIN: false

# Chord that opens the selected entry in the EDITOR for editing.
CLIPBOARD_EDIT_HOTKEY: '^e'

# Applications whose clipboard content is never recorded. Values match the
# process file name (not the window title) and accept `*` / `?` wildcards.
CLIPBOARD_HISTORY_IGNORE_PROCESSES:
  - "keepass*.exe"
  - "1password.exe"
  - "bitwarden.exe"
  - "*bank*.exe"
```

Two independent opt-outs also apply, without any configuration:

- An application can mark its copy as private by putting the
  `ExcludeClipboardContentFromMonitorProcessing` format on the clipboard, or by
  setting `CanIncludeInClipboardHistory` to `0`. Both are the standard Windows
  clipboard-history opt-outs and password managers use them, so such a copy is
  skipped even when the process is not on the ignore list.
- DoRun's own copies are re-recorded deliberately, so its own writes are never
  blocked by the ignore list.

### Filtering the history

A filter box sits directly below the list. It filters **progressively** — the
list narrows on every keystroke — and matches case-insensitively against the
entry's label (kind badge included), its full text, and its file paths:

- several words must **all** match (`report 2026` keeps only entries containing both `report` and `2026`)
- plain substring matching, so what you type is what you see — no fuzzy surprises
- the box starts empty on every open of the popup; the match is shown in the preview pane (or `No entry matches the filter` when nothing matches)

You can also start typing directly in the popup: printable keys are forwarded to
the filter box while the list has focus, so `report` narrows the list without
first clicking the box. `Tab`/`Shift+Tab` still move between the filter box and
the list, and `Up`/`Down` in the box move focus into the list with the query
kept. `Enter` in the box pastes the first (newest) match.

In the popup:

| Key | Action |
|---|---|
| `Up` / `Down` | Move the selection; the full text is previewed below the list |
| type anywhere | Filter the list (text goes to the box below the list) |
| `Enter`, double-click | **Paste** the selected entry into the window the popup was opened from, then close |
| `Shift+Enter` | Same paste, but text-only: a **rich text** entry is pasted as plain text (no formatting), a **file** entry pastes the file's **contents** instead of the file |
| `Ctrl+C` | Copy the selected entry to the clipboard and close (no paste) |
| `Ctrl+Shift+C`, `Ctrl+T` | Copy the selected entry as **plain text only**, dropping RTF/image/file formats |
| `Ctrl+E` | Open the selected entry in the configured `EDITOR` for editing; saving the file replaces the entry |
| `Space`, click the star | Pin the entry (pinned entries stay on top) |
| `Delete` | Remove the selected entry |
| `Ctrl+Delete` | Clear the whole history |
| `Esc` | Clear the filter first; when it is already empty, close **without pasting** — also while the hotkey chord is still held |

This is Ditto's interaction model: `Enter` (and double-click) performs the
paste for you, while `Ctrl+C` only puts the entry on the clipboard so you can
paste it yourself with `Ctrl+V` somewhere else.

`Ctrl+E` (configurable as `CLIPBOARD_EDIT_HOTKEY`) edits the selected entry:

1. its text is written to a scratch file under `%LOCALAPPDATA%\DoRun\temp\`,
2. the editor from `VARS.EDITOR` (or `notepad.exe` when none is set) opens on it,
   the popup hides so the editor has the screen,
3. when the editor exits the file is read back and **replaces** the entry's
   content, then the popup returns with the edited entry selected.

File entries are edited as a path list, one path per line; image entries cannot
be edited (they have no text form) and say so. Closing the editor without
saving, or saving an empty file, leaves the entry untouched.

`Shift+Enter` is the "give me the plain version" variant:

- **rich text** → pasted without the RTF format, so the target keeps no bold,
  colours, or fonts (the entry's stored plain-text form is used)
- **files** → the *contents* of the files are pasted as text, joined with blank
  lines. Files that are binary, unreadable, or over the size budget (2 MB per
  file, 4 MB total) are skipped, and the reason is written to the hotkey debug
  log; the preview/feedback line says how many were skipped
- **text / image** → plain text, exactly like `Ctrl+Shift+C` If the popup was opened from a
window that cannot be found again (for example `/clipboard` from the launcher),
`Enter` still copies the entry and logs why it did not paste.

DoRun can also drive the popup with the clipboard hotkey itself, so the whole cycle stays on one chord:

1. **First press** opens the popup with the newest entry selected.
2. **Further presses**, while the hotkey's modifiers (Ctrl/Alt/Shift/Win) stay held, move the selection down one entry each.
3. **Releasing the modifiers** pastes the selected entry into the window you came from by injecting `Ctrl+V` there — but only when the release follows a deliberate cycle: a second hotkey press, or holding the chord for about a second.
4. **A quick tap** (press and release without walking the selection and within ~1 s) does **not** paste. The popup stays open so `Enter` / `Shift+Enter` / `Ctrl+C` decide what happens. This is Ditto's split: the same hotkey can either be a one-shot "paste the newest entry" gesture or a window opener.
5. **Shift+hotkey** moves the selection up instead — with the default hotkey (`Ctrl` plus the backtick key), holding Shift as well walks back towards the newest entry. This variant is only registered when Shift is not already part of the base hotkey.
6. **Enter / Shift+Enter while the chord is still held** is remembered: the release performs the paste you asked for (normal, or plain-text variant) once the modifiers are physically up.

When the hotkey has no modifiers (for example an `F` key such as `F8`), there is no modifier release that could mark the end of the sequence, so consecutive presses with less than ~0.7 s between them are treated as one sequence, and the paste happens once the presses stop. A single tap of such a hotkey opens the popup without pasting, same as a quick chord tap.

Walking the list with the hotkey and with `Up` / `Down` are alternatives: pressing a key or clicking in the list abandons the hotkey sequence, so nothing is pasted behind your back.

Press `Esc` at any moment — even before you release the hotkey's modifiers — and the popup closes without pasting anything. That release is the normal trigger for pasting the selection, so DoRun explicitly cancels the pending paste; the next hotkey press starts a fresh cycle.

The popup closes when it loses focus or when `Esc` is pressed. Pasting returns focus to the window you came from and the injected `Ctrl+V` lands there, so files land in Explorer, images land in Paint/Word, and rich text keeps its formatting. `/clipboard` opens the same popup from the launcher.

The history is stored in `%LOCALAPPDATA%\DoRun\`:

- `clipboard-history.txt` — the index, one entry per line, newest first. Each line records the kind, the plain text, the file paths, the image size/format, and the content hashes of the blobs.
- `clipboard-blobs\` — the RTF and image payloads, named after their content hash (`<hash>.rtf`, `<hash>.dib`). Identical re-copies reuse the same blob, and blobs no longer referenced by any entry are deleted automatically.

Text entries are capped at 512 KB, blobs at 16 MB, and an index written by an older DoRun (plain text, one entry per line) is migrated in place on first load.

In the list, each row starts with a kind badge (`[TEXT]`, `[RTF]`, `[IMG]`, `[FILE]`), image rows show a real thumbnail, and file rows show the first file name plus `+N more`. Entries are separated by a thin divider line and the selected entry is drawn with a filled highlight, a left accent bar, a bold font, and its rank (`#1`, `#2`, …) on the right. The preview pane below the list shows the image size, the full file list, or the beginning of the text.

### Forcing a console window

Prefix a search with `!` to force the selected item to show its console window for that launch, even when the global default hides it (for example `ALIASES: SHOW_WINDOW: 0`). The marker is stripped before matching, so `!ForwardConeSyncthing` matches and ranks `ForwardConeSyncthing` normally, including its usage history. This only affects launches started from the search box; hotkeys, `STARTUP`, and `CRON` entries keep their configured `show_window` value.

### Command-line arguments

| Argument | Description |
|---|---|
| `/startup`, `-startup`, `--startup` | Run the `STARTUP` group, then keep running. |
| `-run <group>` | Run the named group, then keep running. |
| `/reload`, `-reload`, `--reload` | Ask the running DoRun instance to reload both config files. If no instance is running, start DoRun, perform one reload, and exit. |

`DoRun.exe /reload` is the command-line equivalent of the `/reload` slash command. It is convenient for scripts that edit `DoRun.yaml` or `Command.conf` and want the changes applied immediately.

### Periodic auto reload

DoRun watches both config files and reloads them when their timestamp changes. In addition, the whole configuration can be reloaded on a fixed period, which is useful when files are edited through tools that preserve timestamps or when a reload must happen unconditionally:

```yaml
# Reload both config files every N seconds. 0 (the default) disables it.
CONFIG_AUTO_RELOAD_SECONDS: 300
```

Set it to `0` to turn the periodic reload off. The interval is re-read on every reload, so changing the value takes effect without restarting DoRun. A pending periodic reload is postponed for a moment while the launcher is open and the search box is being typed in.

## File dialogs follow the file manager

Like old Listary versions, DoRun moves a Windows open / save / select-folder
dialog to the folder you were just looking at in a file manager:

1. A file dialog is in front.
2. Switch to an Explorer or Total Commander window (Alt+Tab, taskbar, click).
3. Switch back to the same dialog. It jumps to the folder that window shows.

Details:

- Explorer uses the folder of the active tab. Total Commander uses the folder of
  the active panel.
- Open, Save, and select-folder dialogs navigate immediately via the dialog's
  address bar, so any file name you typed in a Save dialog stays intact and a
  select-folder dialog does not close prematurely. Legacy dialogs without an
  address bar fall back to the file name box + OK button (restoring the typed
  file name afterwards).
- Nothing happens when the file manager shows a location that is not a real
  directory, such as This PC, an archive, or FTP.
- An elevated dialog cannot be changed while DoRun runs unelevated. Windows
  blocks it (UIPI).

Turn it off with:

```yaml
DIALOG_FOLLOW_FILE_MANAGER: false
```

With `HOTKEY_DEBUG_LOG: true`, each step is logged with a `Dialog follow:`
prefix in `hotkey-debug.log`.

## File search through Everything (optional)

DoRun can search the whole disk from the launcher itself, using the index that
[Everything](https://www.voidtools.com) already maintains. The feature needs
Everything **installed and running in the background** (the tray icon is
enough; no search window is required) plus `Everything64.dll` from the
Everything SDK. Everything's own index is reused, so DoRun adds no index of its
own and about 0.1 MB of RAM.

Searching the disk is an explicit mode, not something that happens while typing a
command: enter `/find` and the launcher asks Everything. Normal typing never
queries Everything, so the result list stays a pure launcher search and a file
query cannot slow it down or push command matches around.

In `/find` mode the list holds Everything hits only, and they carry no usage
ranking: opening a file does not change `launch_history`.

```yaml
# Off by default. While off, the DLL is never loaded.
FILE_SEARCH_ENABLED: true

# Load the DLL at startup instead of on the first query (default: false).
FILE_SEARCH_PRELOAD: false

# Cap for one query.
FILE_SEARCH_MAX_RESULTS: 200

# Everything's own match options, passed through untouched.
FILE_SEARCH_MATCH_PATH: false
FILE_SEARCH_MATCH_CASE: false
FILE_SEARCH_REGEX: false

# Always appended to the query (Everything syntax, spaces mean AND),
# e.g. '!\Temp' to exclude a folder.
FILE_SEARCH_QUERY_SUFFIX: ''

# Ctrl+Enter runs this with ${PATH} and ${FILE_DIR} expanded. The default
# reveals the file in Explorer; point it at Total Commander if you prefer.
FILE_SEARCH_REVEAL_COMMAND: 'explorer.exe /select,"${PATH}"'
# FILE_SEARCH_REVEAL_COMMAND: 'C:\totalcmd\TOTALCMD64.EXE /O /T /L="${FILE_DIR}"'

# Ctrl+F opens Everything's own window with the current query.
# Same hotkey syntax as every other hotkey (see "Hotkeys"); empty or `none`
# disables it.
OPEN_IN_EVERYTHING_HOTKEY: '^f'

# Start Everything in the background once if a query finds it unreachable.
FILE_AUTOSTART_EVERYTHING: false

# Explicit DLL path; empty means "probe" (DoRun's own everything\ folder,
# Everything's install directory, Program Files, then PATH).
EVERYTHING_DLL: ''
```

Keys in the launcher:

| Key | Action |
|---|---|
| typing | Launcher search only: no Everything query, so command matching is never mixed with file rows |
| typing in `/find` mode | The text after the prefix goes to Everything as-is, so `ext:`, `regex:`, `|` and `!` all work |
| Enter | Open the selected row: a file hit in `/find` mode (with `VARS.VIEWER` when configured), a launcher item otherwise |
| Ctrl+Enter | `FILE_SEARCH_REVEAL_COMMAND` for the selected file |
| Ctrl+F | Open Everything's own window with the current query (`/find` mode included: the prefix is stripped) |
| `/find <text>` | File-search-only mode: while the box starts with `/find`, the list is nothing but Everything hits (no command matches), and the text after the prefix is what Everything searches. Enter opens the selected file hit. Esc leaves the mode (keeping the text after the prefix as a normal query), and so does backspacing out of the prefix. Closing the launcher ends the mode, so the next session starts from the normal list. |
| `/find` | Enter on the `/find` row puts `/find ` into the box and leaves the caret behind it, so the next keystroke is the query. It is the only way into file search: plain typing stays a launcher search. |
| Copy hotkey (`COPY_COMMAND_HOTKEY`) | Copy the file's full path when a file row is selected |

Notes:

- `/find` is the only entry point for file search, and the prefix stays in the
  box while the mode is active, so `ext:`, `regex:`, `|` and `!` reach Everything
  untouched. Plain typing never sends a query; `FILE_SEARCH_PRELOAD` and the
  DLL are still lazy, so an unused feature costs nothing.
- Queries shorter than two characters are not sent; they would match nearly
  everything.
- Everything hits are the only content of the `/find` list, so a `.exe` / `.lnk`
  the `DIR` scan also indexes still shows up - it is just not deduplicated
  against launcher entries, because there are none in that list.
- `Everything64.dll` is not part of Everything's installer; take it from
  `Everything-SDK.zip` on voidtools.com (MIT), or install the
  `everything-sdk` Scoop package, which puts it where DoRun probes.
- The two packages differ only in how a missing DLL is reported: the static
  build prints an install hint in the status line, the dynamic build stays
  silent (its Scoop manifest depends on `everything-sdk`, so it should never
  happen). The actual search code is identical.
- Everything must not run elevated while DoRun runs unelevated; Windows blocks
  cross-integrity messages (UIPI). The status line says so when it happens.
- The Everything **Lite** build has no IPC and cannot be used.

## Configuration files

DoRun uses two main config files:

- `DoRun.yaml` for launcher behavior, indexing, appearance, history, and the main hotkey.
- `Command.conf` for custom commands, managed hotkeys, scheduled tasks, and startup tasks.

Built-in commands can open both files directly from the launcher.

## `DoRun.yaml`

### Hotkeys

Every hotkey in both config files is written with one syntax - `^` Ctrl, `!` Alt,
`+` Shift, `@` Win, then a key name - whether it opens the launcher, copies a
command line, walks the clipboard history, opens Everything, or launches a command
from `Command.conf`:

```yaml
HOTKEY: '!space'                # open the launcher (the default)
COPY_COMMAND_HOTKEY: '^+c'      # copy the selected command line
CLIPBOARD_HOTKEY: '!`'          # clipboard history
OPEN_IN_EVERYTHING_HOTKEY: '^f'
```

| Key | How it is written |
|---|---|
| Letters / digits | `^!c`, `@1` |
| Function keys | `^F5`, `@F12` (F1-F24) |
| Printable keys | ``!` ``, `^-`, `^-=`, `^,`, `^.`, `^/`, `^;`, `^'`, `^[`, `^]`, `^\` |
| Named keys | `space`, `tab`, `enter`, `esc`, `up`, `down`, `left`, `right`, `home`, `end`, `pgup`, `pgdn`, `insert`, `delete`, `backspace`, `capslock`, `printscreen`, `scrolllock`, `pause`, `apps` |

An empty value, `0` or `none` disables a hotkey; that does not apply to `HOTKEY`,
which always has a value.

Before this unification the launcher's own hotkey was a numeric pair. Those two
keys are still read, but only when `HOTKEY` is absent, so an existing config keeps
working - the equivalent of the default is:

```yaml
# Legacy. Prefer HOTKEY: '!space'.
HOTKEY_MODIFIERS: 1   # 1 = Alt, 2 = Ctrl, 4 = Shift, 8 = Win (MOD_* bits)
HOTKEY_VK: 32         # virtual-key code, 32 = Space
```

When both are present `HOTKEY` wins, and the hotkey debug log notes the old form
once per load.

### Custom variables (`VARS`)

Define reusable variables under `VARS`. Command.conf entries reference them as `${NAME}`.

| Variable | Default | Used by | Description |
|---|---|---|---|
| `EDITOR` | `''` | `builtin:config`, `builtin:cmdconfig` | Path to text editor. Falls back to shell default. |
| `VIEWER` | `''` | `/view <path>` | Path to read-only file viewer. Falls back to `EDITOR`, then shell default. Can reference `${EDITOR}`, e.g. `'${EDITOR} --view'`. |
| `TERMINAL` | `'wt.exe'` | Custom commands | Terminal emulator path. Used in wrapper templates. |
| `CWD_FLAG` | `'-d "${CWD}"'` | Custom commands | Terminal's working-directory argument. `${CWD}` stays as a literal until launch time. |

Optional alias DSL integration uses the `aliasc` compiler:

```yaml
ALIASES:
  FILE: 'C:\~\.config\alias'
  # Optional. Defaults to C:\~\Scoop\apps\aliasc\current\aliasc.exe,
  # then falls back to `scoopx aliasc`.
  COMPILER: 'C:\~\Scoop\apps\aliasc\current\aliasc.exe'
```

When `ALIASES` is configured, DoRun invokes `aliasc` to compile the source for PowerShell, CMD, and POSIX shells. It imports the names reported by `aliasc list --shell powershell` into the launcher; selecting one runs the corresponding generated PowerShell function. The compiler also includes the adjacent `alias.local`, plus a `ShortcutMap.yaml` resolved by aliasc itself: `%USERPROFILE%\.config\ShortcutMap.yaml` when it exists, otherwise a `ShortcutMap.yaml` beside the alias source. Pass a different file with `SHORTCUT_MAP`. Alias items launch through `powershell.exe`, so they show a console window by default; set `SHOW_WINDOW: 0` under `ALIASES` to hide it (value is a `SW_*` constant, default `1`).

`ShortcutMap.yaml` is an alias source in its own right, so `FILE` and `SHORTCUT_MAP` are independent. `aliasc` expands the map even when the configured alias file is missing (it only reports `source ... does not exist` on stderr), and DoRun follows that behaviour: a stale or renamed `FILE` no longer disables the import, and `ALIASES` with only `SHORTCUT_MAP` set is valid. Keep at least one of the two configured; with neither, `ALIASES` stays inert. Changes to `FILE`, `alias.local`, `SHORTCUT_MAP`, and both autodetected `ShortcutMap.yaml` locations invalidate the import cache, so the launcher reimports automatically.

`aliasc` exits with status 0 even when it cannot parse a `ShortcutMap.yaml`; it only prints the error on stderr and then compiles/imports without the mapped entries. DoRun cannot see stderr from a GUI process, so every compiler invocation redirects it into `%LOCALAPPDATA%\DoRun\alias-support\aliasc-<step>.stderr.txt`. A new or changed message is appended (one line per message, newlines joined with `|`) to `aliasc-diagnostics.log` in the same directory and to the hotkey debug log when `HOTKEY_DEBUG_LOG` is on, and it is shown once as a warning the next time the launcher opens. If mapped entries are missing from the launcher, read `aliasc-diagnostics.log` first.

The generated `Edit*` functions run the editor through `$env:EDITOR` (`%EDITOR%` under CMD, `${EDITOR}` under POSIX). An interactive shell profile exports that variable, but DoRun starts `powershell.exe -NoProfile` and `bash` without one, so an unset variable makes every `Edit*` item fail with `BadExpression` on a hidden window - the launcher matches the command and Enter appears to do nothing. DoRun's own `EDITOR` setting (`VARS.EDITOR`, or the legacy top-level `EDITOR`) is therefore the primary editor: the generated runner and bootstraps export it unconditionally, so a configured editor always wins over the environment's value. Only when DoRun has no `EDITOR` configured are the generated scripts left alone, and the inherited `$env:EDITOR` / `%EDITOR%` / `${EDITOR}` decides. Only the executable part of the setting is used, because `& $env:EDITOR <path>` accepts a single command name. Changing `EDITOR` invalidates the import cache so the scripts are regenerated. A launch still hides its console when `SHOW_WINDOW: 0`, so the runner keeps the stderr of the last launch in `alias-support\alias-runner.stderr.txt`: an empty or missing file means the alias ran without errors.

The launcher preview shows each alias's definition body when the installed `aliasc` supports `list --format tsv` (the body is the same single-line form printed by `aliasc`'s `alias-search`). Set `SHOW_DEFINITION: 0` under `ALIASES` to keep the generic `aliasc PowerShell alias: <name>` text instead. Bodies are shown verbatim, so they may expose secrets or private paths on shared screens.

Example:

```yaml
VARS:
  EDITOR: 'code.cmd --wait'
  VIEWER: '${EDITOR} --view'
  TERMINAL: 'wt.exe'
  CWD_FLAG: '-d "${CWD}"'
ALIASES:
  FILE: 'C:\~\.config\alias'
  COMPILER: 'C:\~\Scoop\apps\aliasc\current\aliasc.exe'
  # Optional. 0 = SW_HIDE (no console window for alias items), 1 = SW_SHOWNORMAL.
  # SHOW_WINDOW: 0
  # Optional. Show each alias definition body in the preview (default 1).
  # SHOW_DEFINITION: 0
  # Optional. Override the ShortcutMap.yaml aliasc reads (aliasc defaults to
  # %USERPROFILE%\.config\ShortcutMap.yaml, then the source's directory).
  # FILE and SHORTCUT_MAP are independent; either one alone is enough.
  # SHORTCUT_MAP: 'C:\~\.config\ShortcutMap.yaml'
  # Or use the fallback command:
  # COMPILER: 'scoopx aliasc'
  # TERMINAL: 'pwsh.exe'
  # CWD_FLAG: '-WorkingDirectory "${CWD}"'
```

### Runtime variables

These expand at **launch time** (after config-load-time `${VARS}` expansion):

| Variable | Description |
|---|---|
| `${CMD}` | The item's full `commandLine` |
| `${CWD}` | The item's `workingDirectory` |
| `${CWD_FLAG}` | From `VARS.CWD_FLAG`, cascades `${CWD}` through load→runtime |

Use in wrapper templates in Command.conf:

```
term_wrapper:"${TERMINAL}" ${CWD_FLAG} cmd /k "${CMD}"
```

### Supported settings

- `HOTKEY`
- `HOTKEY_MODIFIERS` (legacy, superseded by `HOTKEY`)
- `HOTKEY_VK` (legacy, superseded by `HOTKEY`)
- `HOTKEY_DEBUG_LOG`
- `COPY_COMMAND_HOTKEY`
- `CONFIG_AUTO_RELOAD_SECONDS`
- `DIALOG_FOLLOW_FILE_MANAGER`
- `CLIPBOARD_HISTORY_ENABLED`
- `CLIPBOARD_HOTKEY`
- `CLIPBOARD_HISTORY_MAX_ROWS`
- `CLIPBOARD_VISIBLE_ITEM_COUNT`
- `CLIPBOARD_CAPTURE_TEXT`
- `CLIPBOARD_CAPTURE_RICH_TEXT`
- `CLIPBOARD_CAPTURE_IMAGES`
- `CLIPBOARD_CAPTURE_FILES`
- `CLIPBOARD_RICH_TEXT_AS_PLAIN`
- `CLIPBOARD_HISTORY_IGNORE_PROCESSES`
- `CLIPBOARD_EDIT_HOTKEY`
- `FILE_SEARCH_ENABLED`
- `FILE_SEARCH_PRELOAD`
- `FILE_SEARCH_MAX_RESULTS`
- `FILE_SEARCH_MATCH_PATH`
- `FILE_SEARCH_MATCH_CASE`
- `FILE_SEARCH_REGEX`
- `FILE_SEARCH_QUERY_SUFFIX`
- `FILE_SEARCH_REVEAL_COMMAND`
- `OPEN_IN_EVERYTHING_HOTKEY`
- `FILE_AUTOSTART_EVERYTHING`
- `EVERYTHING_DLL`
- `HISTORY_ENABLED`
- `HISTORY_DB_PATH`
- `HISTORY_RANK_SUM_LIMIT`
- `HISTORY_DECAY_FACTOR`
- `HISTORY_PRUNE_BELOW`
- `HISTORY_MAX_ROWS`
- `HISTORY_RECENCY_ENABLED`
- `HISTORY_FUZZY_ENABLED`
- `LAUNCHER_CORNER_RADIUS`
- `LAUNCHER_OPACITY`
- `LAUNCHER_VISIBLE_ITEM_COUNT`
- `LAUNCHER_SEARCH_FONT_FAMILY`
- `LAUNCHER_RESULT_FONT_FAMILY`
- `LAUNCHER_SEARCH_FONT_SIZE`
- `LAUNCHER_RESULT_FONT_SIZE`
- `LAUNCHER_BG_COLOR`
- `LAUNCHER_BORDER_COLOR`
- `LAUNCHER_TEXT_COLOR`
- `LAUNCHER_SUBTLE_TEXT_COLOR`
- `LAUNCHER_ACCENT_COLOR`
- `LAUNCHER_SEARCH_BG_COLOR`

Color settings use `#RRGGBB` or `RRGGBB`.
- `ALIASES` (with `FILE`, `COMPILER`, `SHORTCUT_MAP`, `SHOW_WINDOW`, `SHOW_DEFINITION`)
- `SCOOPX` (with `BIN`, `DATA_DIR`, `ENABLED`, `REFRESH_MINUTES`, `LAUNCH_MODE`, `SHOW_WINDOW`, `SHOW_DESCRIPTION`)
- `INDEX_RECURSIVE`
- `INDEX_MAX_DEPTH`
- `INDEX_INCLUDE_PATHEXT`
- `INDEX_EXTENSIONS`
- `DIR` blocks with:
  - `PATH` (supports `%VAR%` and `${VARS}`, e.g. `%APPDATA%\Microsoft\Windows\Start Menu\`; a relative path resolves against `DoRun.yaml`)
  - `INDEX_RECURSIVE`
  - `INDEX_MAX_DEPTH`
  - `INDEX_INCLUDE_PATHEXT`
  - `INDEX_EXTENSIONS`
  - `INDEX_EXCLUDE_DIRS` (same expansion as `PATH`)

If no scan directories are configured, DoRun defaults to indexing:

- `C:\Windows\System32`
- `C:\Program Files`
- `C:\Program Files (x86)`

**The indexed file types have no default**: `INDEX_EXTENSIONS` must list every
suffix DoRun should pick up (for example `.exe` and `.lnk`), or
`INDEX_INCLUDE_PATHEXT: true` must be set to use the `PATHEXT` list. A single
`DIR` block can replace that set for its own folder:

```yaml
INDEX_RECURSIVE: true
# -1 = no limit, 0 = the directory itself only, 1 = one level below it, ...
INDEX_MAX_DEPTH: 3
INDEX_EXTENSIONS:
  - .exe
  - .lnk

DIR:
  - PATH: '%APPDATA%\Microsoft\Windows\Start Menu\'
    # Start Menu shortcuts live several levels down; don't walk far.
    INDEX_MAX_DEPTH: 4
  - PATH: 'C:\Tools\bin'
    # This folder holds scripts too; PATHEXT covers .cmd/.bat/.ps1.
    INDEX_RECURSIVE: false
    INDEX_INCLUDE_PATHEXT: true
```

`INDEX_MAX_DEPTH` only matters while `INDEX_RECURSIVE` is on; `0` is the same as
turning recursion off, and the default `-1` means "walk as deep as the tree
goes". Values are clamped to `-1..255`.

A `PATH` that does not resolve to a directory, and a directory whose extension
set ends up empty, are both skipped and reported in
`%LOCALAPPDATA%\DoRun\scan-directories.log` (and in the hotkey debug log), so a
typo or a forgotten `INDEX_EXTENSIONS` is not mistaken for "the launcher stopped
indexing that folder".

### Scoopx cache (`SCOOPX`)

[scoopx](https://github.com/dodorz/scoopx) runs Scoop packages without installing
them and keeps each one in `%LOCALAPPDATA%\scoopx\cache`. The `SCOOPX` import
brings what those cached packages can run into the launcher, so software that
was run once with `scoopx` and never installed is still searchable.

**It works without any configuration.** With no `SCOOPX` block at all, DoRun
adopts the cache as soon as `%LOCALAPPDATA%\scoopx\cache` exists and a `scoopx`
command is on `PATH` (`scoopx`, `scoopx.bat`, `scoopx.cmd` or `scoopx.exe`).
Add the block only to change something - `ENABLED: 0` turns it off.

```yaml
SCOOPX:
  # 0 turns the import off; it is on by default when a cache is present.
  ENABLED: 1
  # 'scoopx' through PATH, or a full path to scoopx.bat. A .cmd wrapper that
  # forwards %* also works.
  BIN: 'scoopx'
  # Optional. Passed to scoopx as --data-dir, for a cache root elsewhere.
  #DATA_DIR: 'D:\scoopx'
  # Optional. Re-run the export every N minutes even when the cache did not
  # change. Default 0: import once, then only when the cache changes (a run
  # costs about two seconds, because scoopx has to start PowerShell).
  #REFRESH_MINUTES: 10
  # 'direct' (default) runs the cached executable with the package's own
  # environment. 'scoopx' re-enters scoopx instead, which also covers shims
  # and shell scripts, at the cost of a process and a console flash.
  #LAUNCH_MODE: 'direct'
  # SW_* constant for imported items (1 = SW_SHOWNORMAL, 0 = SW_HIDE).
  #SHOW_WINDOW: 1
  # Show the package description in the preview line (default 1).
  #SHOW_DESCRIPTION: 1
```

Each cached package contributes one launcher item per runnable entry: manifest
bins (`aria2c`, `7z`, `mpg123-strip`), manifest shortcuts (`7-Zip File Manager`)
and shims. Helper packages scoopx installed for itself (`7zip`, `lessmsi`) and
reused-dependency junctions are not listed as applications. When two entry points
of one package share a label (a GUI shortcut and a console bin both called
`fmedia`), the first keeps the label and the next is named after its executable
(`fmedia-gui`).

Typing after an item name passes the rest to the program, as with aliases:
`aria2c --version`, `mpg123 -tv track.mp3`.

DoRun asks scoopx for the whole inventory in one call:

```
scoopx cache export --json --compress
```

That command is read-only and offline - no install, no download, no lock - and
is the only supported way to enumerate the cache: the directory layout needs
scoopx's own heuristics, and a plain directory scan loses the environment a
package expects. Paths come back absolute and already resolved, so launching is
a direct `CreateProcessW` with the package's `env_set` values and `env_add_path`
directories applied - no shell round trip, no console window.

scoopx 1.11.0 or newer is required (`cache export` was added there). If the
export fails - scoopx not on `PATH`, an older build, a broken cache - the
launcher keeps the previous import, appends the reason to
`%LOCALAPPDATA%\DoRun\scoopx-support\scoopx-diagnostics.log` and shows it once the
next time the launcher opens. A failed export is not retried for a minute (or
for `REFRESH_MINUTES` when that is set), so a broken scoopx cannot slow down
every launch. The raw export and its stderr stay in that directory for
inspection.

The import runs on the UI thread, like the aliasc import, and costs about two
seconds (mostly PowerShell startup) - once, when the cache changed. After that
the cached item list is reused without starting scoopx at all.

To check the contract without building DoRun:

```
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\verify-scoopx-import.ps1
```

It runs `scoopx --version` and `scoopx cache export`, validates the document
DoRun depends on (statuses, absolute paths, args, env), and prints the launcher
rows that would be created, so a wrong label or a path pointing at another
cache root is visible before the launcher is involved.

## `Command.conf`

`Command.conf` supports several command blocks:

- `STARTUP` — run with `-startup` or `-run STARTUP`
- `CRON`
- `HOTKEY` or `HOTKEYS`
- Named groups (e.g. `WORK{...}`) — run with `-run WORK`

Commands support launch options such as:

- working directory
- show mode
- priority class
- running-process policy
- keep-alive on exit
- inline batch scripts

Running-process policies include:

- launch normally
- skip when already running
- restart existing process
- queue launches
- queue once

### Item property blocks

Every plain item line may carry a property block (the same keys the `STARTUP`,
`CRON` and `HOTKEY` blocks accept), written in one of three forms:

```conf
# block on the item line, closed on its own line
TunnelExpert:ssh -fN tunnel-expert{
    keep_alive: crash_only
    show_window: 0
}

# the same keys on the item line itself
RCloneMac:"ssh -N -L 127.0.0.1:50300:127.0.0.1:10022 tclh"{ keep_alive: crash_only }

# or opened on the next line
Mihomo:%SCOOP%\apps\Mihomo\current\mihomo.exe
    {
    keep_alive: crash_only
    }
```

Inline properties are separated by `;` or a newline. Command options from the
positional fields are applied first, so a block can override them. A line that
ends in `{` but whose brace group does not parse as `key: value` text stays part
of the command line. A block that is never closed drops the item instead of
applying half of it.

### Keep-alive

`keep_alive` makes DoRun restart an item after it exits. It is off by default
and read from the same property block as the options above, so it works for
plain items, `CRON`, `HOTKEY`, `STARTUP` and named-group entries alike:

```conf
0 * * * * "C:\Tool\Sync.exe":"C:\Tool" {
  keep_alive: crash_only
  keep_alive_delay: 5
  keep_alive_max: 3
  keep_alive_window: 600
}
```

| Key | Values | Meaning |
|---|---|---|
| `keep_alive` | `none` (default), `off`, `false`, `0` | Do not watch the process |
| | `crash_only`, `crash` | Restart only when the process exited non-zero |
| | `on`, `always` | Restart no matter how the process ended |
| `keep_alive_delay` | seconds, default 2 | Wait before the relaunch; also the anti-spin guard |
| `keep_alive_max` | default 5, `0` = unlimited | Restarts allowed inside the window |
| `keep_alive_window` | seconds, default 600 | Length of the budget window |

Notes:

- `crash_only` decides on the exit code. Closing a GUI window normally reports
  0, so a window the user closed stays closed. A program that exits non-zero on
  a normal shutdown is restarted anyway, so `on` is opt-in. A console program
  that the user closes usually exits non-zero, so `crash_only` restarts it.
- A failed first launch installs no watchdog: a command that cannot start is
  never retried in a loop.
- The watchdog watches the process the item starts. A launcher that detaches
  (`cmd /c start ...`, `Start-Process`, `ssh -f` on hosts where OpenSSH honours
  it) exits right away, usually with 0, so `crash_only` never sees the death of
  the real process: run the long-lived process in the foreground instead.
  Windows OpenSSH (tested 9.5p2) keeps `ssh` in the foreground even with `-f`,
  so `ssh -fN <alias>` is watched itself.
- The watchdog relaunch bypasses the running-process policy; that policy still
  governs what a scheduled trigger does.
- DoRun quitting, `/reload` and `/kill <name>` all stop the watch. DoRun exiting
  does not kill anything it launched.
- An unparsable `keep_alive` value is reported in `%LOCALAPPDATA%\DoRun\keep-alive.log`
  instead of silently leaving the watchdog off.

## Build

This project targets Windows and builds with MSBuild.

Local build:

```bat
build.bat
```

Specific configuration examples:

```bat
build.bat Release x64
build.bat Debug x64
build.bat StaticRelease x64
```

The build script:

- locates `MSBuild.exe`
- stops a running `DoRun.exe` before building
- builds one or more configurations from `DoRun.sln`

## GitHub Actions

`src/version.h` is the only input to the build workflow. Its four segments mean
`major.minor.patch.build`, and a master push is handled entirely from that file:

| Change in `src/version.h` | Tag | Artifact | GitHub Release |
|---|---|---|---|
| nothing (docs-only commit) | — | — | — |
| `build` only | created automatically | — | — |
| `patch`, `minor` or `major` | created automatically | yes | yes |

Concretely, the workflow:

- runs on every push to `master`, on version tags (with or without a leading
  `v`), and on manual dispatch
- creates the version tag itself when a master push introduces a new
  `src/version.h`. Tags pushed with `GITHUB_TOKEN` do not start another run, so
  each version is built exactly once
- builds both binaries (static and dynamic) whenever a `major`, `minor`, or
  `patch` segment changed, and uploads them as
  `DoRun-<version>-windows-x64.zip` in the run's Artifacts section
- publishes a GitHub Release for any `major`, `minor`, or `patch` change, and
  only when the tag is named exactly like `src/version.h` — a tag push is never
  released under a different tag's name, and a build-only bump never creates a
  release
- always builds on an explicit tag push (even when the tag name disagrees with
  the header — the artifact then carries the header version), and on a manual
  run; a manual run with a version input always publishes, which is the repair
  path for a broken release
- treats a manual run without a version input as a dev build
  (`dev-<sha>`, artifact only)
- never fails just because the version did not change; it simply has nothing to
  do

Bumping the version is therefore the whole release act:

```bat
:: 1) edit src/version.h (major/minor/patch/build)
git commit -am "chore: bump version to 0.4.0.58"
git push origin master
```

The push tags `0.4.0.58`, builds both binaries, and — because `minor` changed —
publishes the release. A `patch`-only bump publishes the same way, just inside
the existing `major.minor` line, while a `build`-only bump is the only change
that tags without building and without a release.

## Versioning

DoRun uses a four-part version number:

```text
major.minor.patch.build
```

Release tags use the `<version>` format (a leading `v` is also accepted):

```text
0.4.0.58
v0.4.0.58
```

`src/version.h` is the single source of truth. `FileVersion` and `ProductVersion`
are compiled from it, the automatic tag name is derived from it, and a release is
only published when the tag agrees with it.

### Who may change the version

`major`, `minor`, and `patch` are changed **only on an explicit instruction**
from the repository owner. Automatic or "opportunistic" version bumps by an
assistant are limited to the `build` segment, because a `major`, `minor`, or
`patch` bump is what makes CI publish a GitHub Release — an accidental bump
would make a work-in-progress build public.

`build` is a running counter: every version bump increments it by 1, and it
is never reset. A higher segment resets only the segments between it and
`build`:

- `major` → reset `minor` and `patch` to `0`, increment `build`
- `minor` → reset `patch` to `0`, increment `build`
- `patch` → increment `patch` and `build`
- `build` only → increment `build`, leave the rest alone

For example, a patch bump of `0.4.0.68` gives `0.4.1.69`.

The full rules (tagging, release gating, artifact names) are in `AGENTS.md`.

## Notes

This is a Windows-specific native launcher focused on keyboard-first workflows and local automation.
