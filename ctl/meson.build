newmctl = executable(
	'newmctl',
	['newmctl.c', 'agent.c', 'connection.c', 'toon.c'],
	include_directories: include_directories('../src/newm'), # minmax.h
	c_args: '-DNEWM_CORE_VERSION="@0@"'.format(meson.project_version()),
	dependencies: [gio, json_c, libpng, math],
	install: true,
)

newm_panel = executable('newm-panel', 'newm-panel.c', c_args: '-D_GNU_SOURCE', dependencies: json_c, install: true)
