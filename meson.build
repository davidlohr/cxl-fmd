# SPDX-License-Identifier: LGPL-2.1
# CXL Fabric Manager Daemon

project(
    'cxl-fmd',
    'c',
    version: '0.1.0',
    license: 'LGPL-2.1',
    meson_version: '>= 0.60.0',
    default_options: [
        'c_std=gnu17',
        'warning_level=2',
        'werror=false',
    ]
)

# Dependencies
# libcxlmi is always the subproject, never a system one: cxl-fmd follows
# libcxlmi head (subprojects/libcxlmi.wrap), which may be ahead of the
# latest release, and tests/meson.build reads the headers of the
# subproject's source
libcxlmi_proj = subproject('libcxlmi', default_options: ['libdbus=enabled'])
libcxlmi_dep = libcxlmi_proj.get_variable('libcxlmi_dep')

microhttpd_dep = dependency('libmicrohttpd', required: true)
jansson_dep = dependency('jansson', version: '>=2.10', required: true)
threads_dep = dependency('threads', required: true)

# Configuration
conf = configuration_data()
conf.set_quoted('FMD_VERSION', meson.project_version())
conf.set_quoted('FMD_NAME', meson.project_name())
conf.set('FMD_DEFAULT_PORT', 8080)

# The configuration file read when --config does not name one: cxl-fmd.conf
# in sysconfdir (/etc for a prefix of /usr), unless -Dconfig_file= says
config_file = get_option('config_file')
if config_file == ''
    config_file = get_option('prefix') / get_option('sysconfdir') / 'cxl-fmd.conf'
endif
conf.set_quoted('FMD_CONFIG_PATH', config_file)

configure_file(
    output: 'config.h',
    configuration: conf
)

# Install schemas (for static hosting by external web server if needed)
subdir('schema/dmtf')
subdir('schema/oem')

# Include directories
inc = include_directories('include', '.')

# Source files
src = files(
    'src/main.c',
    'src/options.c',
    'src/log.c',
    'src/discovery.c',
    'src/sysfs.c',
    'src/topology.c',
    'src/conn_view.c',
    'src/mock.c',
    'src/validate.c',
    'src/tasks.c',
    'src/journal.c',
    'src/pbr.c',
    'src/pid_bind.c',
    'src/route.c',
    'src/switch_events.c',
    'src/event_log.c',
    'src/cci_redfish_map.c',
    'src/dcd.c',
    'src/events.c',
    'src/redfish/messages.c',
    'src/redfish/files.c',
    'src/redfish/server.c',
    'src/redfish/handlers.c',
    'src/redfish/dcd_handlers.c',
)

# cxl-fmd's own registry and schema files, served from the binary
# (src/redfish/files.c): see schema/oem
embed_file = find_program('scripts/embed_file.py')
foreach f : [
    ['CxlHealth.1.0.0.json', 'schema/oem/registries/CxlHealth.1.0.0.json', 'fmd_file_cxl_health_registry'],
    ['Cxl_v1.xml', 'schema/oem/csdl/Cxl_v1.xml', 'fmd_file_cxl_schema'],
]
    src += custom_target(
        'embed-' + f[0],
        input: f[1],
        output: f[0] + '.c',
        command: [embed_file, '@INPUT@', '@OUTPUT@', f[2]],
    )
endforeach

# Build executable
executable(
    'cxl-fmd',
    src,
    include_directories: inc,
    dependencies: [
        libcxlmi_dep,
        microhttpd_dep,
        jansson_dep,
        threads_dep,
    ],
    install: true,
)

# cxl-fmd(8)
install_man('man/cxl-fmd.8')

# An example configuration file, of every setting, with the documentation:
# never into sysconfdir, which is the packager's or the operator's to fill
install_data('docs/cxl-fmd.conf.example',
             install_dir: get_option('datadir') / 'doc' / 'cxl-fmd')

# Tests
if get_option('tests').enabled() or (get_option('tests').auto() and not meson.is_subproject())
    subdir('tests')
endif

# Summary
summary({
    'Version': meson.project_version(),
    'libcxlmi': libcxlmi_dep.found(),
    'libmicrohttpd': microhttpd_dep.found(),
    'jansson': jansson_dep.found(),
}, section: 'Configuration')
