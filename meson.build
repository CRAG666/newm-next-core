project(
    'newm-next-core',
    'c',
    version: '0.4.0',
    license: 'MIT',
    meson_version: '>=1.3',
    default_options : [
        'c_std=c11',
        'warning_level=2',
        'buildtype=release'
    ],
)

add_project_arguments(
	'-Wno-unused-parameter',
	language: 'c',
)

add_project_arguments(
	'-DWLR_USE_UNSTABLE',
	language: 'c',
)

if get_option('custom_renderer').enabled()
    add_project_arguments(
        '-DWM_CUSTOM_RENDERER',
        language: 'c',
    )
endif


# Dependencies

wayland_server = dependency('wayland-server')
wayland_protos = dependency('wayland-protocols', version: '>=1.46')
xkbcommon      = dependency('xkbcommon')
libinput       = dependency('libinput')
pixman         = dependency('pixman-1')
json_c         = dependency('json-c', version: '>=0.15')
xwayland       = dependency('xwayland', required: false)
pthread        = meson.get_compiler('c').find_library('pthread')
math           = meson.get_compiler('c').find_library('m')
cairo          = dependency('cairo')
libpng         = dependency('libpng')
gio            = dependency('gio-unix-2.0')
gdk_pixbuf     = dependency('gdk-pixbuf-2.0').partial_dependency(compile_args: true, includes: true) # See decode_image
libsystemd     = dependency('libsystemd')
pam            = dependency('pam')
lcms2          = dependency('lcms2').partial_dependency(compile_args: true, includes: true) # See wm_icc_load

has_xwayland = xwayland.found() and get_option('xwayland').enabled()

# werror is enabled by wlroots itself - do not let new warnings (compiler, libinput, ...) break the build
wlroots        = subproject('wlroots', default_options: ['default_library=static', 'werror=false', 'color-management=disabled']).get_variable('wlroots')

if has_xwayland
    add_project_arguments(
        '-DWM_HAS_XWAYLAND',
        language: 'c',
    )
endif

subdir('protocols')

if get_option('custom_renderer').enabled()
    subdir('src/wm/shaders')
endif


deps = [
    wlroots,
    wayland_server,
    server_protos,
    xkbcommon,
    libinput,
    pixman,
    lcms2,
    json_c,
    xwayland,
    pthread,
    math
]

sources = [
    background_effect_protos,
    'src/wm/wm.c',
    'src/wm/wm_background_effect.c',
    'src/wm/wm_server.c',
    'src/wm/wm_remote.c',
    'src/wm/wm_renderer.c',
    'src/wm/wm_seat.c',
    'src/wm/wm_keyboard.c',
    'src/wm/wm_pointer.c',
    'src/wm/wm_cursor.c',
    'src/wm/wm_layout.c',
    'src/wm/wm_late.c',
    'src/wm/wm_memory.c',
    'src/wm/wm_output.c',
    'src/wm/wm_content.c',
    'src/wm/wm_view.c',
    'src/wm/wm_view_xdg.c',
    'src/wm/wm_view_layer.c',
    'src/wm/wm_widget.c',
    'src/wm/wm_config.c',
    'src/wm/wm_idle_inhibit.c',
    'src/wm/wm_icc.c',
    'src/wm/wm_drag.c',
    'src/wm/wm_composite.c',
    'src/wm/wm_foreign_toplevel.c',
    'src/wm/wm_input_method.c',
    'src/wm/wm_ipc.c',
    'src/wm/wm_ipc_sway.c',
    'src/wm/wm_protocols.c',
    'src/wm/wm_session_lock.c',
    'src/wm/wm_shader_cache.c',
    'src/wm/wm_tablet.c',
    'src/wm/wm_upload.c',
]

if get_option('custom_renderer').enabled()
    sources += [
        texture_shaders_c,
        primitive_shaders_c,
        quad_shaders_h
    ]
endif

if has_xwayland
    sources += [
        'src/wm/wm_view_xwayland.c',
    ]
endif

incs = include_directories('include')

newm_core = shared_library(
    'newm-core',
    sources,
    version: meson.project_version(),
    soversion: '0',
    include_directories: incs,
    dependencies: deps,
    c_args: '-DNEWM_CORE_VERSION="@0@"'.format(meson.project_version()),
    link_args: '-Wl,--wrap=glCompileShader,--wrap=glGetShaderiv,--wrap=glLinkProgram,--wrap=glTexImage2D,--wrap=glTexSubImage2D,--wrap=glGetIntegerv,--wrap=xcursor_load_theme,--wrap=wlr_drm_syncobj_timeline_check,--wrap=wlr_drm_syncobj_timeline_waiter_init',
    install: true,
)

newm_core_dep = declare_dependency(
    link_with: newm_core,
    include_directories: incs,
    dependencies: deps,
)

install_subdir('include/wm', install_dir: get_option('includedir') / 'newm-core')

import('pkgconfig').generate(
    newm_core,
    name: 'newm-core',
    description: 'Language-independent core of the newm Wayland compositor',
    subdirs: 'newm-core',
)

# The window manager itself: Everything but the language of the configuration
newm = shared_library(
    'newm',
    [
        'src/newm/actions.c',
        'src/newm/anim.c',
        'src/newm/auth.c',
        'src/newm/background.c',
        'src/newm/blocks.c',
        'src/newm/bus.c',
        'src/newm/config.c',
        'src/newm/evdev.c',
        'src/newm/focus.c',
        'src/newm/gesture.c',
        'src/newm/helpers.c',
        'src/newm/ipc.c',
        'src/newm/jump.c',
        'src/newm/keys.c',
        'src/newm/layout.c',
        'src/newm/main.c',
        'src/newm/marks.c',
        'src/newm/overlay.c',
        'src/newm/panels.c',
        'src/newm/scratchpad.c',
        'src/newm/script.c',
        'src/newm/state.c',
        'src/newm/value.c',
        'src/newm/view.c',
        'src/newm/widget.c',
    ],
    version: meson.project_version(),
    soversion: '0',
    dependencies: [newm_core_dep, cairo, gdk_pixbuf, libsystemd, pam],
    c_args: [
        '-D_GNU_SOURCE',
        '-DNEWM_CORE_VERSION="@0@"'.format(meson.project_version()),
        '-DNEWM_BINDIR="@0@"'.format(get_option('prefix') / get_option('bindir')),
        '-DNEWM_DATADIR="@0@"'.format(get_option('prefix') / get_option('datadir') / 'newm'),
    ],
    install: true,
    install_rpath: get_option('prefix') == '/usr' ? '' : get_option('prefix') / get_option('libdir'),
)

newm_dep = declare_dependency(
    link_with: newm,
    include_directories: incs,
)

install_data('resources/wallpaper.jpg', install_dir: get_option('datadir') / 'newm')
install_data('resources/newm-portals.conf', install_dir: get_option('datadir') / 'xdg-desktop-portal')
install_subdir('include/newm', install_dir: get_option('includedir'))

import('pkgconfig').generate(
    newm,
    name: 'newm',
    description: 'The newm Wayland compositor, to be configured in any language',
)

fs = import('fs')
subdir('ctl')
subdir('tests')
