#version 300 es
precision highp float;
precision highp sampler3D;
in vec2 v_texcoord;
out vec4 color;
uniform sampler2D tex;
uniform sampler3D lut;

void main() {
    float size = float(textureSize(lut, 0).x);
    vec3 at = texture(tex, v_texcoord).rgb * ((size - 1.) / size) + 0.5 / size;
    float noise = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715)))) - 0.5;
    color = vec4(texture(lut, at).rgb + noise / 255., 1.);
}
