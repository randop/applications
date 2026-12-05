project('devsecops',
  'cpp',
  version: run_command('cat', 'VERSION', check : true).stdout().strip(),
  default_options: [
    'cpp_std=c++23',
    'buildtype=release',
    'optimization=3',
    'strip=true',
    'b_lto=true',
    'b_ndebug=true'
  ],
  meson_version : '>= 1.0.1'
)

# Dependencies
cmake = import('cmake')

raylib_opts = cmake.subproject_options()
raylib_opts.add_cmake_defines(
    {
        'BUILD_EXAMPLES': false,
        'BUILD_GAMES': false,
        'PLATFORM': 'Desktop',
        'GRAPHICS': 'GRAPHICS_API_OPENGL_33',
    },
)
raylib_proj = cmake.subproject('raylib', options: raylib_opts)
raylib_dep = raylib_proj.dependency('raylib')

raygui_proj = subproject(
    'raygui',
    default_options: [
        'warning_level=0',
        'werror=false',
    ],
)
raygui_inc = raygui_proj.get_variable('raygui_inc')

x11_dep  = dependency('x11')
gl_dep   = dependency('gl')
xi_dep   = dependency('xi')
xrandr_dep = dependency('xrandr')
xcursor_dep = dependency('xcursor')

spdlog_dep = dependency(
  'spdlog',
  version: '>=1.17',
  default_options: [
    'compile_library=false',
    'std_format=enabled',
  ],
)

libsystemd_dep = dependency('libsystemd')

liburing_dep = dependency('liburing')

boost_dep = dependency(
    'boost',
    required: true,
    version: '>=1.92.0',
    static: true,
    modules: ['filesystem', 'container', 'context'],
)

# Configuration files
config_sources = files('src/config.cpp')

# Configuration
conf = configuration_data()
conf.set('PROJECT_NAME', meson.project_name())
conf.set('PROJECT_VERSION', meson.project_version())
conf.set('PROJECT_DESCRIPTION', '<DevSecOps>')
if get_option('buildtype').startswith('release')
  conf.set('SPDLOG_ACTIVE_LEVEL', 'SPDLOG_LEVEL_INFO')
  conf.set('SPDLOG_DEFAULT_LEVEL', 'spdlog::level::info')
else
  conf.set('SPDLOG_ACTIVE_LEVEL', 'SPDLOG_LEVEL_TRACE')
  conf.set('SPDLOG_DEFAULT_LEVEL', 'spdlog::level::trace')
endif

conf.set('DEVSECOPS_WINDOW_WIDTH', '800')
conf.set('DEVSECOPS_WINDOW_HEIGHT', '600')
conf.set('DEVSECOPS_FULLSCREEN', 'false')
conf.set('DEVSECOPS_HIGH_DPI', 'true')
conf.set('DEVSECOPS_VSYNC', 'true')
conf.set('DEVSECOPS_MSAA_SAMPLES', '4')
conf.set('DEVSECOPS_PROBE_STALE_TIMEOUT', '10')
conf.set('DEVSECOPS_LOG_FONT_SIZE', '16.0f')
conf.set('DEVSECOPS_LOG_LINE_HEIGHT', '22.0f')
conf.set('DEVSECOPS_MAX_LOG_LINES', '50')

config_h = configure_file(
    input: 'config.h.in',
    output: 'config.h',
    configuration: conf
)

# Source files
sources = files(
    'src/main.cpp',
    'src/sysmon.cpp',
    'src/opsd_client.cpp'
) + config_sources

opsd_sources = files(
    'src/opsd.cpp',
    'src/opsd_service.cpp',
    'src/journal_reader.cpp',
    'src/dmesg_reader.cpp'
) + config_sources

# Configuration source file
config_sources = files('src/config.cpp')

# Executable
executable('devsecops',
    sources,
    dependencies: [
      boost_dep,
      raylib_dep,
      x11_dep,
      gl_dep,
      xi_dep,
      xrandr_dep,
      xcursor_dep,
      spdlog_dep,
      liburing_dep,
    ],
    install: true,
    include_directories: [
      include_directories('include'),
      raygui_inc,
    ],
    cpp_args: [
      '-Wall',
      '-Wextra',
    ]
)

# Root opsd daemon.  Runs as a systemd service and serves ProbeStatus over an
# abstract Unix socket.
executable('opsd',
    opsd_sources,
    dependencies: [
      boost_dep,
      libsystemd_dep,
      spdlog_dep,
      liburing_dep,
    ],
    install: true,
    include_directories: [
      include_directories('include'),
    ],
    cpp_args: [
      '-Wall',
      '-Wextra',
    ]
)

# Install configuration files (as examples)
install_data(
  'etc/devsecops.conf.example',
  install_dir: get_option('sysconfdir')
)

install_data(
  'etc/opsd.conf.example',
  install_dir: get_option('sysconfdir')
)
