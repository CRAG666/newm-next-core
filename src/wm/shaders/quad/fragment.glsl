#ifdef GL_FRAGMENT_PRECISION_HIGH
precision highp float;
#else
precision mediump float;
#endif
varying vec2 v_texcoord;
uniform sampler2D tex;

/* Blurred areas have more than 8 bits, the noise is too weak to change those which do not */
#define DITHER (0.7 / 255.)

void main() {
    float noise = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715)))) - 0.5;
    gl_FragColor = vec4(texture2D(tex, v_texcoord).rgb + noise * DITHER, 1.);
}
