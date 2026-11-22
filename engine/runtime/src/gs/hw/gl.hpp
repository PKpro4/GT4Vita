#pragma once

// The GL the hardware GS renderer is written against: the GLES2 subset vitaGL implements.
#ifdef __vita__
#include <vitaGL.h>
// tools/vitagl-depth-off.patch (upstream/vitaGL/libvitaGL.a); the SDK's vitaGL.h lacks it.
extern "C" void vglSetFramebufferDepthOff(GLuint id, GLboolean off);
#else
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#ifndef GL_DEPTH24_STENCIL8
#define GL_DEPTH24_STENCIL8 GL_DEPTH24_STENCIL8_OES
#endif
#endif
