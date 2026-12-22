# OpenGL ES beside Metal

iOS 27 has `OpenGLES.framework` and no driver under it. `libhakios-opengl.dylib`, put into a program by `etc/inject.conf`, gives
`EAGLContext` one: `opengl_core.c` fills the context's table of `gl*` functions with Mesa's, and Mesa is panfrost, straight on
the Mali (`HakiosMali`), the same driver the Metal side ends in. Both can run at once: the window server draws with Metal, the
program with OpenGL ES, and the GPU's slots are shared out by the kernel. From ios-hyper (NOTICE.md), changed for this phone:

- a renderbuffer has the layer's own pixels, never fewer (`gl_scale=` is for tests);
- a frame of an OpenGL ES 3 context is blitted by the GPU into the IOSurface CoreAnimation shows. `gl_blit=0`, an OpenGL ES 2
  context, or a surface the library does not take: read back and turned by the processor.

State: runs on the phone beside Metal (GLTest, the test application, at 110 to 120 frames a second). Not yet tried in a game.

Mesa's `libOSMesa.8.dylib` (`components/metal/tools/mesa/hakios-osmesa`, a front end of Mesa main) is configured with
`-Dgallium-drivers=panfrost -Dgles2=enabled -Dgles1=disabled -Dopengl=false -Degl=disabled -Dglx=disabled -Dllvm=disabled
-Dmesa-clc=system -Dprecomp-compiler=system -Dshader-cache=enabled`. `components/testapps/build.sh` builds the rest, and two
applications that draw the same picture, one with each.
