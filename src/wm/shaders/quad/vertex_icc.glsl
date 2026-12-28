#version 300 es
in vec2 pos;
in vec2 texcoord;
out vec2 v_texcoord;

void main() {
    gl_Position = vec4(pos, 1.0, 1.0);
    v_texcoord = texcoord;
}
