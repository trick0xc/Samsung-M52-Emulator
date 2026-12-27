#pragma once

#include <windows.h>

#include <GL/gl.h>
#include <GL/glcorearb.h>
#include <GL/wglext.h>

// Funções do OpenGL 4.6 que o driver da placa exporta (a opengl32.dll só tem as da versão 1.1).
#define DM2Q_GL_FUNCTIONS(X)                                       \
    X(PFNGLATTACHSHADERPROC, glAttachShader)                       \
    X(PFNGLBINDBUFFERPROC, glBindBuffer)                           \
    X(PFNGLBINDBUFFERBASEPROC, glBindBufferBase)                   \
    X(PFNGLBINDBUFFERRANGEPROC, glBindBufferRange)                 \
    X(PFNGLBINDFRAMEBUFFERPROC, glBindFramebuffer)                 \
    X(PFNGLBINDTEXTUREUNITPROC, glBindTextureUnit)                 \
    X(PFNGLBINDVERTEXARRAYPROC, glBindVertexArray)                 \
    X(PFNGLBLENDCOLORPROC, glBlendColor)                           \
    X(PFNGLBLENDEQUATIONSEPARATEIPROC, glBlendEquationSeparatei)   \
    X(PFNGLBLENDFUNCSEPARATEIPROC, glBlendFuncSeparatei)           \
    X(PFNGLCHECKNAMEDFRAMEBUFFERSTATUSPROC, glCheckNamedFramebufferStatus) \
    X(PFNGLCLEARNAMEDFRAMEBUFFERFIPROC, glClearNamedFramebufferfi) \
    X(PFNGLCLEARNAMEDFRAMEBUFFERFVPROC, glClearNamedFramebufferfv) \
    X(PFNGLCLEARTEXSUBIMAGEPROC, glClearTexSubImage)               \
    X(PFNGLCLIENTWAITSYNCPROC, glClientWaitSync)                   \
    X(PFNGLCOLORMASKIPROC, glColorMaski)                           \
    X(PFNGLCOMPILESHADERPROC, glCompileShader)                     \
    X(PFNGLCOPYIMAGESUBDATAPROC, glCopyImageSubData)               \
    X(PFNGLCREATEBUFFERSPROC, glCreateBuffers)                     \
    X(PFNGLCREATEFRAMEBUFFERSPROC, glCreateFramebuffers)           \
    X(PFNGLCREATEPROGRAMPROC, glCreateProgram)                     \
    X(PFNGLCREATESAMPLERSPROC, glCreateSamplers)                   \
    X(PFNGLCREATESHADERPROC, glCreateShader)                       \
    X(PFNGLCREATETEXTURESPROC, glCreateTextures)                   \
    X(PFNGLCREATEVERTEXARRAYSPROC, glCreateVertexArrays)           \
    X(PFNGLDEBUGMESSAGECALLBACKPROC, glDebugMessageCallback)       \
    X(PFNGLDELETEFRAMEBUFFERSPROC, glDeleteFramebuffers)           \
    X(PFNGLDELETEPROGRAMPROC, glDeleteProgram)                     \
    X(PFNGLDELETESHADERPROC, glDeleteShader)                       \
    X(PFNGLDELETESYNCPROC, glDeleteSync)                           \
    X(PFNGLDISABLEIPROC, glDisablei)                               \
    X(PFNGLENABLEIPROC, glEnablei)                                 \
    X(PFNGLFENCESYNCPROC, glFenceSync)                             \
    X(PFNGLGETPROGRAMBINARYPROC, glGetProgramBinary)               \
    X(PFNGLGETPROGRAMINFOLOGPROC, glGetProgramInfoLog)             \
    X(PFNGLGETPROGRAMIVPROC, glGetProgramiv)                       \
    X(PFNGLGETSHADERINFOLOGPROC, glGetShaderInfoLog)               \
    X(PFNGLGETSHADERIVPROC, glGetShaderiv)                         \
    X(PFNGLGETSTRINGIPROC, glGetStringi)                           \
    X(PFNGLGETTEXTURESUBIMAGEPROC, glGetTextureSubImage)           \
    X(PFNGLLINKPROGRAMPROC, glLinkProgram)                         \
    X(PFNGLMAPNAMEDBUFFERRANGEPROC, glMapNamedBufferRange)         \
    X(PFNGLNAMEDBUFFERSTORAGEPROC, glNamedBufferStorage)           \
    X(PFNGLNAMEDFRAMEBUFFERDRAWBUFFERSPROC, glNamedFramebufferDrawBuffers) \
    X(PFNGLNAMEDFRAMEBUFFERTEXTURELAYERPROC, glNamedFramebufferTextureLayer) \
    X(PFNGLPROGRAMBINARYPROC, glProgramBinary)                     \
    X(PFNGLPROGRAMPARAMETERIPROC, glProgramParameteri)             \
    X(PFNGLPROGRAMUNIFORM4IPROC, glProgramUniform4i)               \
    X(PFNGLSAMPLERPARAMETERIPROC, glSamplerParameteri)             \
    X(PFNGLBINDSAMPLERPROC, glBindSampler)                         \
    X(PFNGLSHADERSOURCEPROC, glShaderSource)                       \
    X(PFNGLSTENCILFUNCSEPARATEPROC, glStencilFuncSeparate)         \
    X(PFNGLSTENCILMASKSEPARATEPROC, glStencilMaskSeparate)         \
    X(PFNGLSTENCILOPSEPARATEPROC, glStencilOpSeparate)             \
    X(PFNGLTEXTUREPARAMETERIPROC, glTextureParameteri)             \
    X(PFNGLTEXTURESTORAGE3DPROC, glTextureStorage3D)               \
    X(PFNGLTEXTURESUBIMAGE3DPROC, glTextureSubImage3D)             \
    X(PFNGLUSEPROGRAMPROC, glUseProgram)

#define DM2Q_GL_DECLARE(type, name) extern type name;
DM2Q_GL_FUNCTIONS(DM2Q_GL_DECLARE)
#undef DM2Q_GL_DECLARE

namespace GlApi
{
    // Cria a janela escondida e o contexto 4.6 na thread que chama, e o deixa corrente nela. Nulo se o driver não serve.
    bool Open(char* description, int capacity);
    void Close();

    // Outro contexto que enxerga os mesmos shaders, para uma thread que compila. Criar na thread do principal e tornar corrente na que vai
    // usá-lo.
    struct Shared
    {
        HWND window;
        HDC device;
        HGLRC context;
    };

    bool OpenShared(Shared& shared);
    bool MakeCurrent(const Shared& shared);
    bool HasExtension(const char* name);
}
