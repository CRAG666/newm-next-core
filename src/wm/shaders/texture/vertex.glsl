uniform mat3 proj;
uniform vec2 texcoords[4];
attribute vec2 pos;
varying vec2 v_position;
varying vec2 v_texcoord;

void main() {
    gl_Position = vec4(proj * vec3(pos, 1.0), 1.0);
    v_position = pos;
    /* The one of this corner as it is, in the order top right, top left, bottom right, bottom left */
    v_texcoord = texcoords[int(1. - pos.x + 2. * pos.y)];
}
