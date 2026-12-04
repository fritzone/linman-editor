# LMedit

A small **WYSIWYG** editor for Linux Magazine article files (plain ISO Latin 1text with `@L:`, `@ZT:`, `@KT:` ... paragraph tags and `<I>`, `<B>`, `<C>`,`<U>` inline tags).

![Screenshot](/home/fld/work/p/linman-editor/teaser.png)

## Build and run

    sudo apt install libsdl2-dev libsdl2-ttf-dev libsdl2-image-dev   # if missing
    make
    ./lmedit <linux_magazine_article.txt>

Fonts are found with `fc-match`: Times New Roman (body), Arial (headings, boxes), Courier New (code), with Liberation fonts as a fallback. File dialogs use `zenity` when it is installed, otherwise you type the path in the status bar.

The editor draws in software, so it never touches OpenGL (on some displays creating a GL context fails with a fatal `GLX` X error). To try hardware rendering anyway, run it as `LMEDIT_GPU=1 ./lmedit`.

To put it in the desktop menu with its pen icon (`lmedit.svg`), run `make install` (installs into `~/.local`; set `PREFIX` to change that).

## Toolbar

The toolbar uses the standard freedesktop icons from your icon theme (the `gtk-icon-theme-name` in `~/.config/gtk-3.0/settings.ini`, here Breeze), and falls back to other installed themes and finally to text labels. Set `LMEDIT_ICON_THEME=oxygen` (or any installed theme) to pick another one. Hover over a button for a tooltip with its keyboard shortcut. Paragraph styles are chosen from the drop-down list next to the clipboard buttons.

## What you see

* Each paragraph shows its tag in the left margin (`@L:`, `@ZT:`, `@KL:` ...).
* Boxouts are shaded blue, info and author boxes yellow, tables green.
* Images are shown from the files next to the article; the file name above each picture is editable.
* The status bar shows the current paragraph type and a live word count.
* The document map on the left lists the title, the boxouts and the Info box at the top level, with the subtitles and their listings and tables below; click an entry to jump there. The section you are reading is highlighted. F9 or the toolbar button hides it.
* The scrollbar on the right can be dragged, or clicked above or below the thumb to move a page; the mouse wheel and Page Up/Down work too.

## Formatting

| Action | Keys / button |
|---|---|
| Bold, italic, code, URL | Ctrl+B, Ctrl+I, Ctrl+E, Ctrl+U |
| Body text `@L:` | Ctrl+0 (written as `@KL:`/`@IL:` inside boxes) |
| Title, subtitle, teaser | Ctrl+1, Ctrl+2, Ctrl+3 |
| Topic, author, caption | Ctrl+4, Ctrl+5, Ctrl+6 |
| Code lines `@LI:`, table rows `@TL:` | Ctrl+7, Ctrl+8 |
| Figure, listing box, boxout, table, info box, author box | insert buttons on the toolbar |
| Renumber figures, listings, tables and their references | Ctrl+R |

Enter starts a new paragraph (in code blocks and tables, a new line; Enter on an empty last line leaves the block). Pasting text that contains `@XX:` tags inserts it as formatted paragraphs. F1 shows all shortcuts.

## On save

The file is written as ISO Latin 1 (curly quotes, dashes and ellipses are converted on input), and the editor warns about unclosed boxes, missing image files, images without captions, and figures, listings or tables that the text never mentions. Loading and saving an untouched article gives back the same bytes.

## Errors:

Please report errors using github's own error reporting tool
