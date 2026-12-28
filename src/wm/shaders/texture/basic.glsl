void main() {
    float covered = coverage();
    if(covered <= 0.) discard;
    gl_FragColor = filtered(v_texcoord) * alpha * covered;
}
