# Dirlane

Dirlane is a keyboard-first file manager and file picker for Linux/X11, written in C11 with [CUI](https://github.com/mattmezza/cui). It follows the [mwm](https://github.com/mattmezza/mwm) palette and works with [Launch](https://github.com/mattmezza/launch) and [View](https://github.com/mattmezza/view).

![Dirlane's details view with favorites, the folder tree, and the file inspector](screenshots/details.webp)

## Install

The installer verifies the release checksum and installs the executable to `~/.local/bin`, along with the desktop entry, Geist fonts, and portal backend. Run the same command to upgrade.

```sh
curl -fsSL https://raw.githubusercontent.com/mattmezza/dirlane/main/install.sh | sh
```

Pass `-s -- v0.3.3` after `sh` to install a specific release. Set `DIRLANE_INSTALL_DIR` to choose an alternate binary directory. Releases include statically linked x86-64 and AArch64 binaries.

For a source build, install a C compiler, Make, pkg-config, and the development packages for X11, Xext, Cairo with Xlib, Pango, Fontconfig, GLib/GIO, libarchive, and libwebp. The Makefile uses the vendored CUI revision.

```sh
git clone https://github.com/mattmezza/dirlane
cd dirlane
sudo make clean install
```

For a user install from source, run `make clean install PREFIX="$HOME/.local"`. The package supports `DESTDIR` for staging.

## Browse and manage files

Run `dirlane` or `dirlane ~/Downloads` to open a window. Repeat the command or press **Ctrl+N** to open another. Use `--reuse` to navigate an existing window. `dirlane --reveal ~/Downloads/report.pdf` selects the file in the window that handles commands. Add `--new-window` to reveal it separately.

Dirlane scales its interface using the desktop's XSETTINGS DPI, the `Xft.dpi` X resource, or the X server's DPI, in that order. Open windows update when the desktop setting or X resource changes. Window sizes in `config.ini` use 96-DPI units, so `width=1120` opens at 2240 pixels on a 192-DPI display when space allows.

Details view has configurable, resizable columns. Icons view shows image thumbnails. Compact view packs filenames into columns. Sequence opens selected folders in columns to the right. Drag a column's right edge to resize it. Dirlane remembers the width for that folder, including when you open it as the first column. Scroll vertically within each column, or use **Shift+wheel**, horizontal scrolling, or the bottom scrollbar to move across columns. Tree expands folders inline and uses the same metadata columns as Details. Expand with the disclosure arrow or the **Right** key. **Show parent folder** adds a `..` row at the top of the current folder. In Sequence and Tree it appears only at the root of the listing.

Drag either sidebar divider to resize it. The inspector opens automatically for a single selection. Its Preview tab can open the file in View or let you choose another app. Right-click the inspector button or use **Automatic inspector** in the View menu to switch between automatic mode and manual control with **F4**.

| Shortcut | Action |
| --- | --- |
| **Ctrl+N**, **Ctrl+W** | Open a new window or close the current one. |
| **Ctrl+L**, **/** | Edit the path, or fuzzy-search the current folder. Use **Ctrl+←/→** to move by word. |
| **Alt+←/→**, **Alt+↑** | Go back, forward, or up to the parent. |
| **Shift+←/→/↑/↓**, **Ctrl+click** | Extend the selection or toggle individual items. |
| **Ctrl+1/2/3/4/5**, **Ctrl+±**, **Ctrl+0** | Switch between Details, Icons, Compact, Sequence, and Tree, zoom, or reset zoom. You can also drag the status-bar slider or click the percentage to reset. |
| **Ctrl+H**, **Ctrl+T**, **F4**, **Space** | Toggle hidden files, thumbnails, the inspector, or open a preview in View. |
| **Ctrl+Shift+H** | Show or hide the parent folder row. |
| **Ctrl+X/C/V**, **Ctrl+Shift+C** | Cut, copy, paste, or copy the selected paths as text. |
| **Delete** or **Backspace**, **Ctrl+Z** | Move selected items to Trash, or undo the last Trash move or bulk rename. |
| **Shift+Enter**, **Ctrl+Shift+N** | Rename the selection, or create and name a folder in place. |

Drag files onto a folder or into another Dirlane window to move them. Hold **Alt** at drop time to copy. **Ctrl** also copies. The drag preview updates as you press or release the modifier, and shows a count for multi-file drags. You can also drag local files into or out of apps that support X11 file drops. Dirlane requests a move by default when dragging out, and can fall back to a copy for apps that only accept copies. Hover over a folder to open it while dragging. Set `drag-hover-ms` in `[navigation]` to change the 1500 ms delay, or set it to `0` to disable hover opening.

Drag a folder onto Favorites to pin it. Drag a favorite up or down to reorder it. Right-click a favorite for its options. Trash is always pinned. Right-click a ZIP, TAR, TAR.GZ, or GZ file to extract it here or choose a destination. Right-click an empty part of the file listing for **Sort by…**. The **Copy path** menu item is available for a single selection. Cut and copy work across apps using the X11 clipboard.

Select two or more files or folders, right-click, and choose **Zip** to create `Archive.zip` in their closest shared folder. If that name is taken, Dirlane uses `Archive (2).zip` or the next available number.

The status bar shows the count and size of visible items or the current selection, plus free space. Folder totals use files directly in the listing. In Trash, use **Restore** to put items back, **Delete permanently…** for the selection, or **Empty Trash…** for all items, including ones hidden by a filter. Permanent deletion asks for confirmation.

Bulk rename previews names and flags collisions as you type. Add a counter or a fixed-length random ID before or after the original name, in the current sort order. Turn off **Keep name** to build new names from the prefix, suffix, and IDs. **Keep extension** controls the extension separately. Click any proposed name to edit it individually.

The Devices section of the sidebar can mount local disks when UDisks is installed. System volumes may require authorization.

| Icon view and preview | Bulk rename dialog |
| --- | --- |
| ![Icons view with image thumbnails and the Open in View and Open in options in the inspector](screenshots/icons.webp) | ![Bulk rename preview replacing the original filenames with numbered archive names](screenshots/rename.webp) |

![Compact view at 200% zoom with two files selected, showing the Trash actions](screenshots/trash.webp)

The NASA Image and Video Library provided the [Apollo 8](https://images.nasa.gov/details/as08-14-2383), [Apollo 11](https://images.nasa.gov/details/as11-40-5903), [Apollo 17](https://images.nasa.gov/details/as17-148-22727), and [STS-41B](https://images.nasa.gov/details/s84-27017) photos in the screenshots.

## Pick files and integrate with the desktop

The command-line picker writes NUL-delimited absolute paths. Press **Ctrl+W** to cancel the picker with exit status `1`. Pass `--folder`, `--save NAME`, `--multiple`, `--glob PATTERN`, or `--mime TYPE` as needed.

```sh
dirlane pick --from "$HOME/Downloads" --multiple --mime 'image/*' | xargs -0 -r printf '%s\n'
dirlane ctl status
dirlane ctl reveal ~/Downloads/report.pdf
dirlane ctl help
```

The command socket is private to your user and display. `dirlane --socket` prints its path. One browsing window handles commands at a time. When it closes, another open window takes over. The `SOCK_SEQPACKET` protocol takes NUL-terminated arguments in one packet and replies with ASCII `0` or `1` followed by the result or error. `ctl status`, `list`, `selection`, `favorites`, and `bulk plan` return JSON.

**Launch** finds Dirlane through its desktop entry. To reveal the selected file result in Dirlane with **Alt+Enter**, put `reveal-command=dirlane --reveal` in Launch's `[files]` section. You can also add a `[workflow Dirlane]` group with `command=dirlane`.

**Default file manager.** Run `xdg-mime default io.github.mattmezza.dirlane.desktop inode/directory` to open folders in Dirlane. For browser and application **Show in Folder** actions, install the bundled `org.freedesktop.FileManager1.service` from `share/dirlane` into `$XDG_DATA_HOME/dbus-1/services/` (usually `~/.local/share/dbus-1/services/`). Run `busctl --user call org.freedesktop.DBus /org/freedesktop/DBus org.freedesktop.DBus ReloadConfig` to refresh D-Bus activation. If another file manager already owns that name, quit it or log in again.

**Default file picker.** Add the following entry to the existing `[preferred]` section of `~/.config/xdg-desktop-portal/portals.conf`, or to the desktop-specific portal config your session uses. Set `default=gtk` in that section if you are creating the config from scratch on a GTK-based X11 setup. Reload D-Bus activation using the command above after installing Dirlane, then restart `xdg-desktop-portal.service` in your user session. Applications that use the XDG FileChooser portal, including Helium and Chromium builds with portal support, then open Dirlane for file, folder, and save dialogs.

```ini
[preferred]
org.freedesktop.impl.portal.FileChooser=dirlane
```

Launch applications on the same D-Bus session as the desktop portal. For GTK applications using native file dialogs, `GTK_USE_PORTAL=1` or `GDK_DEBUG=portals` can enable portal use, depending on the GTK version. Qt offers an `xdgdesktopportal` platform theme. If you already use qt5ct or qt6ct, select **XDG Desktop Portal** under **Standard dialogs**. Applications that draw their own file dialogs continue to use them.

## Configure

The annotated [config.ini](config.ini) lists every default. Copy it to `${XDG_CONFIG_HOME:-$HOME/.config}/dirlane/config.ini`. Dirlane uses the live Xresources palette at startup, with `dirlane.*` overrides and `mwm.*` fallbacks. INI overrides win. The defaults use Geist for text and Geist Mono for numbers and compact labels.

The INI supplies the starting layout for every folder. Dirlane remembers each folder's view, sort, column widths, zoom, hidden files, parent row, and thumbnail settings under `${XDG_STATE_HOME:-$HOME/.local/state}/dirlane/`. Sidebar widths and favorites are shared across folders. Set `remember-layout=false` to start each folder with the configured layout, and `remember-favorites=false` to start each window with the configured favorites. The Home and Refresh toolbar buttons are off by default. Enable them under `[toolbar]` or use **Alt+Home** and **F5**.

## Develop and release

Run `make check` with Xvfb, xdotool, xclip, xrdb, xprop, D-Bus, and Python 3 installed. It exercises the X11 window, DPI scaling, file operations, script picker, and FileChooser backend. The model and CUI renderer are separate from the X11 window and selection protocols so a Wayland host can reuse them.

`make release name=v0.3.1` creates a draft for the pushed commit and dispatches the release workflow. GitHub Actions builds and tests each static executable before attaching it, its checksum, the installer bundle, and the relinking materials, then publishes the release.

[MIT](LICENSE).
