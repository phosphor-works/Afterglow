<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# Feedback Glow

Afterglow does not install this pack. [Copy it](../README.md) into the `shaders` directory of your configuration first.

This example retains bright pixels in a half-resolution target with feedback, in linear light.
The image pass adds an afterimage and preserves current glyphs.

Add `"feedback-glow"` to `Shaders.pane`.
Use `Shaders.text` instead to retain only glyphs.
Enable [scene-controls](../../packages/scene-controls/README.md) for presets, intensity, decay, save and reset.

`strength: 0` preserves the input appearance. It does not stop animation or reduce target memory.
Remove the shader from configuration to stop its frame loop and release GPU resources.

See the [shader pass API](../../../docs/SHADER-API.md) for the complete render graph contract.
See [Phosphor](../../phosphor/README.md) for the full scene.
