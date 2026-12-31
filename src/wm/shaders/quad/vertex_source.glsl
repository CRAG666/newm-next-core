uniform vec4 source;
attribute vec2 pos;
varying vec2 v_texcoord;

/* Of the texture only what is between two of its corners, which are passed on as they are */
void main() {
    gl_Position = vec4(2. * pos - 1., 1.0, 1.0);
    v_texcoord = vec2(pos.x > .5 ? source.z : source.x, pos.y > .5 ? source.w : source.y);
}
