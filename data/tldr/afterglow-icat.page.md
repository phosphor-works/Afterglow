# afterglow-icat

> Show images in the terminal with kitty's graphics protocol.
> Reads PNG, JPEG, GIF, WebP, BMP, TIFF and netPBM; with ImageMagick also AVIF, HEIC, JPEG XL, QOI, SVG, TGA, ICO and CUR.
> A directory shows every image in it; http, https and ftp URLs are downloaded with curl.

- Show an image:

`afterglow icat {{image.png}}`

- Show every image in a directory:

`afterglow icat {{directory}}`

- Show an image from a URL:

`afterglow icat {{https://example.com/image.png}}`

- Show image data from standard input:

`{{command}} | afterglow icat --stdin=yes`

- Scale to the screen height instead of the width:

`afterglow icat --fit=height {{image.png}}`

- Do not scale the image:

`afterglow icat --fit=none {{image.png}}`

- Show the image in a rectangle of cells:

`afterglow icat --place {{40x20@10x5}} {{image.png}}`

- Align the image to the left:

`afterglow icat --align=left {{image.png}}`

- Scale a small image up to fill the area:

`afterglow icat --scale-up {{image.png}}`

- Draw the image over a white background:

`afterglow icat --background '#fff' {{image.png}}`

- Mirror the image horizontally:

`afterglow icat --mirror=horizontal {{image.png}}`

- Remove every image on the screen:

`afterglow icat --clear`

- Remove images from the screen and scrollback and free their data:

`afterglow icat --clear-all`

- Check whether the terminal shows images:

`afterglow icat --detect-support`

- Print the window size in pixels:

`afterglow icat --print-window-size`

- Use a known window size instead of asking the terminal:

`afterglow icat --use-window-size {{80,24,1200,800}} {{image.png}}`

- Send image data in escape codes:

`afterglow icat --transfer-mode=memory {{image.png}}`

- Show an image through Unicode placeholders so it survives full-screen programs:

`afterglow icat --unicode-placeholder {{image.png}}`

- Show an image through tmux:

`afterglow icat --passthrough=tmux {{image.png}}`

- Play an animation once:

`afterglow icat --loop=0 {{animation.gif}}`

- Wait for a key press before exiting:

`afterglow icat --hold {{image.png}}`

- Leave the cursor after the image:

`afterglow icat --no-trailing-newline {{image.png}}`

- Decode with ImageMagick:

`afterglow icat --engine=magick {{image.svg}}`

<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
