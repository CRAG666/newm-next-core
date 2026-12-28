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

server_protos = declare_dependency(sources: server_protos_headers)
