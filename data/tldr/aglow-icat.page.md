# aglow-icat

> Show images in the terminal with kitty's graphics protocol.
> Reads PNG, JPEG, GIF, WebP, BMP, TIFF and netPBM; with ImageMagick also AVIF, HEIC, JPEG XL, QOI, SVG, TGA, ICO and CUR.
> A directory shows every image in it; http, https and ftp URLs are downloaded with curl.

- Show an image:

`aglow icat {{image.png}}`

- Show every image in a directory:

`aglow icat {{directory}}`

- Show an image from a URL:

`aglow icat {{https://example.com/image.png}}`

- Show image data from standard input:

`{{command}} | aglow icat --stdin=yes`

- Scale to the screen height instead of the width:

`aglow icat --fit=height {{image.png}}`

- Do not scale the image:

`aglow icat --fit=none {{image.png}}`

- Show the image in a rectangle of cells:

`aglow icat --place {{40x20@10x5}} {{image.png}}`

- Align the image to the left:

`aglow icat --align=left {{image.png}}`

- Scale a small image up to fill the area:

`aglow icat --scale-up {{image.png}}`

- Draw the image over a white background:

`aglow icat --background '#fff' {{image.png}}`

- Mirror the image horizontally:

`aglow icat --mirror=horizontal {{image.png}}`

- Remove every image on the screen:

`aglow icat --clear`

- Remove images from the screen and scrollback and free their data:

`aglow icat --clear-all`

- Check whether the terminal shows images:

`aglow icat --detect-support`

- Print the window size in pixels:

`aglow icat --print-window-size`

- Use a known window size instead of asking the terminal:

`aglow icat --use-window-size {{80,24,1200,800}} {{image.png}}`

- Send image data in escape codes:

`aglow icat --transfer-mode=memory {{image.png}}`

- Show an image through Unicode placeholders so it survives full-screen programs:

`aglow icat --unicode-placeholder {{image.png}}`

- Show an image through tmux:

`aglow icat --passthrough=tmux {{image.png}}`

- Play an animation once:

`aglow icat --loop=0 {{animation.gif}}`

- Wait for a key press before exiting:

`aglow icat --hold {{image.png}}`

- Leave the cursor after the image:

`aglow icat --no-trailing-newline {{image.png}}`

- Decode with ImageMagick:

`aglow icat --engine=magick {{image.svg}}`

<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
