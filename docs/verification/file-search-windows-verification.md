# File search (Everything) verification

Checklist for DoRun's optional file search through the Everything SDK
(`FILE_SEARCH_ENABLED`). The SDK adapter lives in `src/everything_search.*`.

Unlike the clipboard checks these are mostly manual: the feature depends on a
third-party process that cannot be installed on a clean CI runner. The only
automatable case is the graceful "DLL missing" degradation, which can be forced
with `EVERYTHING_DLL` pointing at a non-existent file.

## Preconditions

- Everything 1.4.1.1032 or 1.5.0.1424b installed and running (the tray icon is
  enough; no search window needed).
- `Everything64.dll` reachable: installed `everything-sdk` package, a copy in
  DoRun's own `everything\` folder, or `EVERYTHING_DLL` pointing at it.
- DoRun and Everything at the same privilege level (both unelevated or both
  elevated).
- `FILE_SEARCH_ENABLED: true` in `DoRun.yaml`. A fresh DoRun process picks it
  up on its own; `/reload` is only needed for an already running one.

## Results

| # | Check | Expected |
|---|---|---|
| 0 | `FILE_SEARCH_ENABLED: false` (default) | `hotkey-debug.log` shows no `File search:` line; `/find` absent from the builtin list; DLL never loaded (process has no `Everything64.dll` module) |
| 1 | Enable, never open the launcher | DoRun's private memory unchanged (lazy load: nothing happens until the first query) |
| 2 | Open the launcher, type 1 character | No query sent (minimum 2 characters) |
| 3 | Type `DoRun.vcxproj` (no `/find`) | No file rows at all: plain typing never queries Everything, the list is launcher-only |
| 3a | Open the launcher and type a command name that also exists as a file (e.g. `notepad`) | Only launcher rows; no Everything row is added below them |
| 4 | Enter on a file row | File opens; `launch_history` unchanged (`sqlite3 history.db "select count(*) from launch_history"` before/after) |
| 5 | Ctrl+Enter on a file row | `FILE_SEARCH_REVEAL_COMMAND` runs; the file is selected in Explorer (or in Total Commander when configured) |
| 6 | Ctrl+F | Everything's own window opens with the query already in its search box |
| 7 | `/find <text>` | The search box is replaced by `<text>` and file rows appear |
| 7a | Enabling the feature needs no reload: restart DoRun with `FILE_SEARCH_ENABLED: true`, then open the launcher and type `/` | The builtin list already contains the `/find` row (a cold start parses `FILE_SEARCH_*` before the item list is built) |
| 7b | Same cold start, `/find DoRun` + Enter | The box stays at `/find DoRun`, the list holds file hits only (no command rows), and Enter opens the selected hit |
| 7c | Type `/find ` and then `ext:md dorun` | Only file rows, no command matches, and the results equal what Everything itself returns for `ext:md dorun` |
| 7d | Backspace from `/find x` back to `/find` and further to `/fin` | Leaving the mode restores the normal merged list; the `/find` builtin row is reachable again |
| 7g | `/find DoRun`, then Esc | The box becomes `DoRun` and the merged list (command rows included) is back; a second Esc closes the launcher |
| 7h | `/find DoRun`, then close the launcher (Esc twice or focus loss) and reopen it | The box is empty and the merged list is back: the find mode does not outlive the launcher session |
| 7e | Enter on the `/find` row | The box becomes `/find ` with the caret after the space, and the list is empty with the "Type to search files" status |
| 7f | `/find x` with `FILE_SEARCH_ENABLED: false` | The status line says the feature needs enabling; no command rows either |
| 8 | Everything query syntax | `ext:md dorun`, `regex:^DoRun.*\.(h|cpp)$` and `!\.git` behave exactly as in Everything |
| 9 | `FILE_SEARCH_QUERY_SUFFIX: '!\Temp'` then query | `\Temp` results are excluded from DoRun's list |
| 10 | `FILE_SEARCH_MAX_RESULTS: 20` | At most 20 file rows in `/find` mode, even when Everything finds more |
| 11 | `/find notepad.exe` where `DIR` also indexes `notepad` | The file row appears: find mode renders Everything hits only and does not deduplicate against launcher entries |
| 12 | `taskkill /im Everything.exe`, then query | Status line says Everything is not running; DoRun stays responsive |
| 13 | Same kill, `FILE_AUTOSTART_EVERYTHING: true` | First query starts `Everything.exe -startup`, status shows `Starting Everything…`, results appear within ~10 s; a second launcher open does not start another process |
| 14 | `EVERYTHING_DLL: 'C:\nonexistent\Everything64.dll'` | `/reload` then a query: static build shows the install hint, dynamic build stays silent; `hotkey-debug.log` has exactly one `File search: DLL not found` |
| 15 | Everything running elevated, DoRun not | Status says "not running (or runs elevated while DoRun does not)"; no crash |
| 16 | Everything Lite installed | Same "not running" status; nothing else breaks |
| 17 | Arrow up/down through the `/find` list | Description line shows file path/size/date for every row; no extra IPC (log shows no new query) |
| 18 | Type in `/find` mode, then backspace to shorten the query | Results follow; no stale rows from the longer query |
| 19 | Type `/find x`, close the launcher, reopen, then type a command | The box is empty on reopen and the typed command produces launcher rows only (the mode does not outlive the session) |
| 20 | `/reload` after disabling the feature | DLL unloaded (`Everything64.dll` gone from the module list), `/find` gone from the builtin list, status cleared |
| 21 | `HOTKEY_DEBUG_LOG: true`, then type plain launcher queries for a while | No `File search:` line appears: only `/find` mode issues a query |

## Notes

- File search has exactly one entry point: the `/find` prefix. Plain typing is
  a launcher search and never queries Everything, so the two sources are never
  mixed in one list.
- Everything must be present for checks 4–21; the feature is a thin client over
  its index, so "no Everything" is indistinguishable from "no results" unless
  check 12/16 passes.
- `HOTKEY_DEBUG_LOG: true` gives one `File search: <n> hits in <ms> ms for
  "<query>"` line per real query; use it to prove the cache works (check 17).
