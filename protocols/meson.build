wayland_scanner = find_program('wayland-scanner')
wl_protocol_dir = wayland_protos.get_variable('pkgdatadir')
wlr_protocol_dir = meson.project_source_root() / 'subprojects/wlroots/protocol'

# wlroots contains the code, but does not provide those headers included by its own ones
server_protos_headers = []
foreach name : ['wlr-layer-shell-unstable-v1', 'wlr-output-power-management-unstable-v1']
	server_protos_headers += custom_target(
		name + '-server-header',
		output: name + '-protocol.h',
		command: [wayland_scanner, 'server-header', wlr_protocol_dir / name + '.xml', '@OUTPUT@'],
	)
endforeach


background_effect_xml = wl_protocol_dir / 'staging/ext-background-effect/ext-background-effect-v1.xml'
background_effect_protos = [
	custom_target(
		'ext-background-effect-v1-server-header',
		output: 'ext-background-effect-v1-protocol.h',
		command: [wayland_scanner, 'server-header', background_effect_xml, '@OUTPUT@'],
	),
	custom_target(
		'ext-background-effect-v1-code',
		output: 'ext-background-effect-v1-protocol.c',
		command: [wayland_scanner, 'private-code', background_effect_xml, '@OUTPUT@'],
	),
]

server_protos = declare_dependency(sources: server_protos_headers)
