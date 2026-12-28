void main() {
    float covered = coverage();
    if(covered <= 0.) discard;

    vec2 at = v_texcoord;
    if(lock_perc > 0.0001){
        vec2 center = v_texcoord - 0.5;
        float r = length(center);
        float a = atan(center.y, center.x) + lock_perc * 10.0 * (0.5 - r);
        at = 0.5 + r * vec2(cos(a), sin(a));
    }
    gl_FragColor = filtered(at) * alpha * covered;
}
