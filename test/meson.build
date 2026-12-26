test_compiler_flags = compiler_flags + ['-UTEST_DIR', '-DTEST_DIR="' + join_paths(meson.current_source_dir(), 'res') + '"']

if lib_type == 'static'
    test_compiler_flags += ['-DTVG_STATIC']
endif

test_dep = []
if host_machine.system() == 'darwin'
    test_dep += declare_dependency(link_args: ['-framework', 'Cocoa', '-framework', 'IOKit'])
endif

test_file = [
    'src/testAccessor.cpp',
    'src/testAnimation.cpp',
    'src/testCanvas.cpp',
    'src/testEngine.cpp',
    'src/testFill.cpp',
    'src/testInitializer.cpp',
    'src/testLottie.cpp',
    'src/testMain.cpp',
    'src/testPaint.cpp',
    'src/testPicture.cpp',
    'src/testSavers.cpp',
    'src/testScene.cpp',
    'src/testShape.cpp',
    'src/testText.cpp'
]

if gl_engine
    if host_machine.system() == 'darwin'
        test_dep += dependency('appleframeworks', modules: ['OpenGL'])
        test_compiler_flags += ['-DTHORVG_GL_TEST_SUPPORT']
    else
        test_egl_dep = dependency('egl', required: false)
        if gl_variant == 'OpenGL ES'
            test_gl_dep = dependency('glesv2', required: false)
            if not test_gl_dep.found()
                test_gl_dep = cc.find_library('GLESv2', required: false)
            endif
        else
            test_gl_dep = dependency('gl', required: false)
        endif

        if test_egl_dep.found() and test_gl_dep.found()
            test_dep += [test_egl_dep, test_gl_dep]
            test_compiler_flags += ['-DTHORVG_GL_TEST_SUPPORT']
        endif
    endif
endif

if wg_engine
    test_wgpu_dep = dependency('wgpu_native', required: false)

    if test_wgpu_dep.found()
        test_dep += test_wgpu_dep
        test_compiler_flags += ['-DTHORVG_WG_TEST_SUPPORT']
    endif
endif

unit_tests = executable('tvgUnitTests',
    test_file,
    include_directories : headers,
    link_with : thorvg_lib,
    cpp_args : test_compiler_flags,
    dependencies : test_dep)

test('Unit Tests', unit_tests)

lottie_expression_tests = executable('tvgLottieExpressionTests',
    ['src/testMain.cpp', 'src/testLottieExpressions.cpp'],
    include_directories : headers,
    link_with : thorvg_lib,
    cpp_args : test_compiler_flags,
    dependencies : test_dep)

test('Lottie Expression Tests', lottie_expression_tests)

if cpu_engine and png_loader and lottie_loader and get_option('threads')
    image_args = test_compiler_flags
    image_deps = []
    if gl_engine and host_machine.system() == 'windows'
        image_args += ['-DTVG_TEST_WGL']
        image_deps += [cc.find_library('opengl32'), cc.find_library('gdi32'), cc.find_library('user32')]
    endif
    image_tests = executable('tvgLottieImageTests',
        'src/testLottieImages.cpp',
        include_directories : headers,
        link_with : thorvg_lib,
        cpp_args : image_args,
        dependencies : image_deps)
    foreach workers : ['0', '1', '2']
        test('Lottie Images ' + workers, image_tests, args : workers, timeout : 90)
    endforeach
endif
