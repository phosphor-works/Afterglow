// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later
#version 450

// Resolves a multisampled mesh target into a single-sampled texture through
// the graphics color block instead of a render-pass resolve attachment.
// This avoids RADV GFX12 compute-resolve DCC corruption and gives QRhi a
// shader-read transition on the multisampled texture between frames.

layout(binding = 0) uniform sampler2DMS sourceTexture;

layout(location = 0) out vec4 fragColor;

void main()
{
    ivec2 coord = ivec2(gl_FragCoord.xy);
    int samples = textureSamples(sourceTexture);
    vec4 sum = vec4(0.0);
    for (int i = 0; i < samples; ++i)
        sum += texelFetch(sourceTexture, coord, i);
    fragColor = sum / float(samples);
}
