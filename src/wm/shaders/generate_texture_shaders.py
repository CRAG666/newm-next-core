import json
import os
import sys

base = os.path.join(os.path.dirname(os.path.realpath(__file__)), 'texture')
output, *names = sys.argv[1:]

PRECISION = """#ifdef GL_FRAGMENT_PRECISION_HIGH
precision highp float;
#else
precision mediump float;
#endif
"""

# In the order of wm_renderer_add_texture_shaders
KINDS = [
    "#define SAMPLER sampler2D\n#define TEXEL(texel) (texel)\n",
    "#define SAMPLER sampler2D\n#define TEXEL(texel) vec4((texel).rgb, 1.)\n",
    "#define SAMPLER samplerExternalOES\n#define TEXEL(texel) (texel)\n",
]
EXTERNAL = "#extension GL_OES_EGL_image_external : require\n"


def read(name: str) -> str:
    with open(os.path.join(base, name + ".glsl")) as file:
        return file.read()


vertex, common = read("vertex"), read("common")

with open(output, "w") as out:
    out.write('#define _POSIX_C_SOURCE 200809L\n#include "wm/wm_renderer.h"\n#include "wm/shaders/wm_shaders.h"\n\n')
    out.write("bool wm_texture_shaders_init(struct wm_renderer* renderer){\n")
    out.write(f"    wm_renderer_init_texture_shaders(renderer, {len(names)});\n    return true")
    for name in names:
        sources = [vertex]
        for kind in KINDS:
            extension = EXTERNAL if "External" in kind else ""
            sources.append(f"{extension}{PRECISION}#define MAX_TAPS 8\n{kind}{common}{read(name)}")
        out.write(f' &&\n        wm_renderer_add_texture_shaders(renderer, "{name}", {", ".join(map(json.dumps, sources))})')
    out.write(";\n}\n")
