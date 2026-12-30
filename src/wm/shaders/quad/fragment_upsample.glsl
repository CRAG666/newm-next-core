precision PRECISION float;
varying vec2 v_texcoord;
uniform sampler2D tex;

uniform float width;
uniform float height;
uniform float padding_l;
uniform float padding_t;
uniform float padding_r;
uniform float padding_b;
uniform float cornerradius;

uniform vec2 halfpixel;
uniform float offset;

/* Of the area within the padding, with antialiased corners */
float coverage() {
    vec2 first = vec2(padding_l, padding_t), last = vec2(width - padding_r, height - padding_b);
    if(any(lessThan(gl_FragCoord.xy, first)) || any(greaterThan(gl_FragCoord.xy, last))) return 0.;
    vec2 corner = max(first + cornerradius - gl_FragCoord.xy, gl_FragCoord.xy - last + cornerradius);
    if(corner.x <= 0. || corner.y <= 0.) return 1.;
    return clamp(cornerradius - length(corner) + .5, 0., 1.);
}

void main() {
    float covered = coverage();
    if(covered <= 0.) discard;

    vec4 sum = texture2D(tex, v_texcoord + vec2(-halfpixel.x * 2.0, 0.0) * offset);
    sum += texture2D(tex, v_texcoord + vec2(-halfpixel.x, halfpixel.y) * offset) * 2.0;
    sum += texture2D(tex, v_texcoord + vec2(0.0, halfpixel.y * 2.0) * offset);
    sum += texture2D(tex, v_texcoord + vec2(halfpixel.x, halfpixel.y) * offset) * 2.0;
    sum += texture2D(tex, v_texcoord + vec2(halfpixel.x * 2.0, 0.0) * offset);
    sum += texture2D(tex, v_texcoord + vec2(halfpixel.x, -halfpixel.y) * offset) * 2.0;
    sum += texture2D(tex, v_texcoord + vec2(0.0, -halfpixel.y * 2.0) * offset);
    sum += texture2D(tex, v_texcoord + vec2(-halfpixel.x, -halfpixel.y) * offset) * 2.0;
    gl_FragColor = vec4(sum.rgb / 12., 1.) * covered;
}
