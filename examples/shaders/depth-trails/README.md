<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# Depth Trails

Afterglow does not install this pack. [Copy it](../README.md) into the `shaders` directory of your configuration first.

Add `"depth-trails"` to `Shaders.background` to test the terminal shader stages.
This is an API example. [Phosphor](../../phosphor/README.md) provides a complete scene.

The pack is a render graph of three passes (the `graph` key of `metadata.json`).
The `field` pass generates a moving field and auxiliary depth.
The `trail` pass reads that field and depth, blends its previous frame and forwards depth.
The final pass uses `uDepthBuffer` to light the field.
A `pVertex` stage pulses the size of an oversized quad.
The quad's size changes which pixels run. It does not move the content, because the final pass computes `uv` from the pixel position.
Mirror sampling keeps the shifted edge of the `field` target continuous without sampling another pane.

Enable [scene-controls](../../packages/scene-controls/README.md) for the **Edit scene parameters and presets** command.
Use it to change intensity or enter an image path.
Paths can be pack-relative, absolute or begin with `~/`.
An empty path restores a transparent image.
An image changes when its transition completes. You can save images in presets.
Each image permits 16 MiB encoded data, 4096 pixels per side and four megapixels decoded.

Two half-resolution RGBA16F passes with auxiliary depth count approximately 31.6 MiB of the buffer budget at 1080p or 126.6 MiB at 4K.
Remove the pack to release its targets and stop animation.
See the [shader pass API](../../../docs/SHADER-API.md) for pass order, coordinates, reset rules and shared memory limits.
