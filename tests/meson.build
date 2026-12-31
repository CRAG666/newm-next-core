client_protocols = []
foreach xml : [
	'staging/ext-background-effect/ext-background-effect-v1.xml',
	'stable/viewporter/viewporter.xml',
	'stable/xdg-shell/xdg-shell.xml',
	'staging/ext-foreign-toplevel-list/ext-foreign-toplevel-list-v1.xml',
	'staging/ext-image-capture-source/ext-image-capture-source-v1.xml',
	'staging/ext-image-copy-capture/ext-image-copy-capture-v1.xml',
	'staging/ext-session-lock/ext-session-lock-v1.xml',
	'staging/fractional-scale/fractional-scale-v1.xml',
	'unstable/text-input/text-input-unstable-v3.xml',
	wlr_protocol_dir / 'input-method-unstable-v2.xml',
	wlr_protocol_dir / 'wlr-layer-shell-unstable-v1.xml',
	wlr_protocol_dir / 'virtual-keyboard-unstable-v1.xml',
]
	name = fs.stem(xml)
	client_protocols += custom_target(
		name + '-client-header',
		output: name + '-client-protocol.h',
		command: [wayland_scanner, 'client-header', wl_protocol_dir / xml, '@OUTPUT@'],
	)
	client_protocols += custom_target(
		name + '-client-code',
		output: name + '-client-protocol.c',
		command: [wayland_scanner, 'private-code', wl_protocol_dir / xml, '@OUTPUT@'],
	)
endforeach

test_host = executable('test-host', 'host.c', dependencies: newm_core_dep)
test_client = executable('test-client', 'client.c', client_protocols, dependencies: [dependency('wayland-client'), xkbcommon])

test_env = {'XDG_CACHE_HOME': meson.current_build_dir() / 'cache'}
test('core', find_program('python3'), args: ['-B', files('test_core.py'), test_host, test_client, newmctl], env: test_env, timeout: 120)

test_newm_host = executable('test-newm-host', 'newm_host.c', 'fakes.c', dependencies: [newm_core_dep, newm_dep, json_c, pam], export_dynamic: true, c_args: '-D_GNU_SOURCE')
test('units', executable('test-units', ['units.c', '../ctl/toon.c', '../ctl/connection.c'], dependencies: [newm_core_dep, newm_dep, json_c]))
test('newm', find_program('python3'), args: ['-B', files('test_newm.py'), test_newm_host, test_client, newmctl, newm_panel], env: test_env, timeout: 120)
