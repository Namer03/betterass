project('betterass', 'c', version: '0.1.0', license: 'ISC',
        default_options: ['c_std=gnu11', 'buildtype=release', 'warning_level=2'])

cc = meson.get_compiler('c')
deps = [
    cc.find_library('m', required: false),
    dependency('threads'),
    dependency('freetype2'),
    dependency('harfbuzz'),
    dependency('fribidi', version: '>=1.0'),
    dependency('zlib'),
]
flags = ['-D_GNU_SOURCE', '-Wno-missing-field-initializers']
flags += cc.get_supported_arguments('-fno-trapping-math', '-fno-math-errno')

system = host_machine.system()
if system == 'windows' and cc.get_id() == 'gcc'
    unaligned = '-Wa,-muse-unaligned-vector-move'
    flags += cc.links('int main(void) { return 0; }', args: unaligned) ? unaligned : '-DBA_NO_AVX2'
endif

fontconfig = dependency('fontconfig', required: false)
if fontconfig.found()
    deps += fontconfig
    flags += '-DBA_FONTCONFIG'
endif
unibreak = dependency('libunibreak', required: false)
if unibreak.found()
    deps += unibreak
    flags += '-DBA_UNIBREAK'
endif
iconv = dependency('iconv', required: false)
if iconv.found()
    deps += iconv
    flags += '-DBA_ICONV'
endif

sysfont = 'src/sysfont_none.c'
if system == 'windows'
    sysfont = 'src/sysfont_windows.c'
    deps += cc.find_library('gdi32')
elif system in ['darwin', 'ios', 'tvos']
    sysfont = 'src/sysfont_apple.c'
    deps += dependency('appleframeworks', modules: ['CoreFoundation', 'CoreText'])
elif system == 'android'
    sysfont = 'src/sysfont_android.c'
    deps += cc.find_library('dl')
endif

gpu_src = []
placebo = dependency('libplacebo', version: '>=7', required: get_option('gpu'))
if placebo.found()
    deps += placebo
    gpu_src = files('src/gpu.c')
endif

inc = include_directories('include', 'include/ass')
name = get_option('libass-name') ? 'ass' : 'betterass'
map = meson.current_source_dir() / 'src/exports.map'
link_args = cc.get_supported_link_arguments('-Wl,--version-script=' + map)

all_inc = [inc, include_directories('src')]
neon = host_machine.cpu_family() == 'arm' ? ['-funsafe-math-optimizations'] : []
kernels = static_library('kernels', 'src/field.c', 'src/path.c', 'src/raster.c', 'src/stamp.c',
    include_directories: all_inc,
    dependencies: deps, c_args: flags + neon)

betterass = library(name,
    'src/crumb.c', 'src/eval.c', 'src/font.c', 'src/index.c', 'src/layout.c', 'src/letter.c', 'src/library.c', 'src/map.c', 'src/mask.c',
    'src/mosaic.c', 'src/num.c', 'src/outline.c', 'src/pool.c', 'src/program.c',
    'src/render.c', 'src/sheet.c', 'src/sketch.c', 'src/spare.c', 'src/sys.c',
    'src/tiles.c', sysfont,
    'src/track.c', 'src/unpack.c',
    gpu_src,
    include_directories: all_inc,
    link_whole: kernels,
    dependencies: deps, c_args: flags, link_args: link_args, link_depends: 'src/exports.map',
    version: name == 'ass' ? '9.4.1' : '0.1.0', soversion: name == 'ass' ? '9' : '0',
    install: true)
gpu = placebo.found()
betterass_dep = declare_dependency(include_directories: inc, link_with: betterass)

install_headers('include/ass/ass.h', 'include/ass/ass_types.h', subdir: 'ass')
if gpu
    install_headers('include/ass/ass_gpu.h', subdir: 'ass')
endif
import('pkgconfig').generate(betterass, name: 'lib' + name, filebase: 'lib' + name,
    version: name == 'ass' ? '0.17.5' : meson.project_version(),
    description: 'ASS/SSA subtitle renderer')
