#version 300 es
in vec2 pos;
out vec2 v_texcoord;

void main() {
    gl_Position = vec4(2. * pos - 1., 1.0, 1.0);
    v_texcoord = pos;
}
