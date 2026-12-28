/* SAMPLER, and TEXEL for what is in it, are added by generate_texture_shaders.py */
varying vec2 v_position;
varying vec2 v_texcoord;
uniform SAMPLER tex;
uniform float alpha;

uniform vec4 bounds;
uniform vec2 taps;
uniform vec2 tap_step;

uniform float width;
uniform float height;

uniform float padding_l;
uniform float padding_t;
uniform float padding_r;
uniform float padding_b;
uniform float cornerradius;
uniform float lock_perc;

vec4 texel(vec2 at) {
    return TEXEL(texture2D(tex, clamp(at, bounds.xy, bounds.zw)));
}

/* Average of everything below the pixel. Each tap is one of four texels already */
vec4 filtered(vec2 at) {
    if(taps.x * taps.y < 1.5) return texel(at);
    vec2 first = at - tap_step * (taps - 1.) / 2.;
    vec4 sum = vec4(0.);
    for(int i=0; i<MAX_TAPS; i++){
        if(float(i) >= taps.x) break;
        for(int j=0; j<MAX_TAPS; j++){
            if(float(j) >= taps.y) break;
            sum += texel(first + tap_step * vec2(float(i), float(j)));
        }
    }
    return sum / (taps.x * taps.y);
}

/* Of the area within the padding, with antialiased corners */
float coverage() {
    float x = v_position.x * width;
    float y = v_position.y * height;

    if(x < padding_l || y < padding_t || x > width - padding_r || y > height - padding_b) return 0.;
    if(cornerradius <= 0.) return 1.;
    vec2 corner = vec2(
        max(cornerradius + padding_l - x, x - (width - cornerradius - padding_r)),
        max(cornerradius + padding_t - y, y - (height - cornerradius - padding_b)));
    if(corner.x <= 0. || corner.y <= 0.) return 1.;
    return clamp(cornerradius - length(corner) + 0.5, 0., 1.);
}
