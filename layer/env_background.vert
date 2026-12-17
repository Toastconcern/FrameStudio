#version 450

// Draw the home across the eye view without relying on SteamVR's reconstructed room geometry.
layout(set = 0, binding = 0, std140, row_major) uniform CompositorFrame {
    layout(offset = 64) mat4 eyeFromTracking;
    mat4 clipFromEye;
    layout(offset = 464) vec2 distortionUvScale;
    layout(offset = 472) vec2 distortionUvOffset;
} frame;
layout(set = 0, binding = 11) uniform texture2D distortion;
layout(set = 0, binding = 27) uniform sampler distortionSampler;

layout(location = 1) out vec3 worldPos;

void main() {
    // Tessellate the lens map so nonlinear distortion is applied across the view.
    const int grid = 64; // matches kBackgroundVertices
    const ivec2 corners[6] = ivec2[6](ivec2(0, 0), ivec2(1, 0), ivec2(0, 1),
                                     ivec2(0, 1), ivec2(1, 0), ivec2(1, 1));
    int cell = gl_VertexIndex / 6;
    vec2 uv = vec2(ivec2(cell % grid, cell / grid) + corners[gl_VertexIndex % 6]) / float(grid);
    vec2 ndc = (uv - frame.distortionUvOffset) / frame.distortionUvScale;
    vec2 distorted = textureLod(sampler2D(distortion, distortionSampler), uv, 0.0).xy;
    gl_Position = vec4(distorted, 0.5, 1.0);

    vec4 eyePos = inverse(frame.clipFromEye) * vec4(ndc, 0.5, 1.0);
    worldPos = (inverse(frame.eyeFromTracking) * (eyePos / eyePos.w)).xyz;
}
