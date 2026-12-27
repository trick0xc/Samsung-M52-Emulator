#include "GlApi.hpp"

#include <cstdio>
#include <cstring>

#define DM2Q_GL_DEFINE(type, name) type name;
DM2Q_GL_FUNCTIONS(DM2Q_GL_DEFINE)
#undef DM2Q_GL_DEFINE

static constexpr const char* WINDOW_CLASS = "dm2q-gpu";

static constexpr int CONTEXT_ATTRIBUTES[] = { WGL_CONTEXT_MAJOR_VERSION_ARB, 4, WGL_CONTEXT_MINOR_VERSION_ARB, 6,
                                              WGL_CONTEXT_PROFILE_MASK_ARB, WGL_CONTEXT_CORE_PROFILE_BIT_ARB, 0 };

static HWND window;
static HDC deviceContext;
static HGLRC renderContext;
static PFNWGLCREATECONTEXTATTRIBSARBPROC createContext;

template <typename T>
static bool Load(T& function, const char* name)
{
    const PROC address = wglGetProcAddress(name);

    static_assert(sizeof(function) == sizeof(address));
    std::memcpy(&function, &address, sizeof(function));

    return address != nullptr;
}

static bool Fail(char* description, int capacity, const char* why)
{
    std::snprintf(description, static_cast<std::size_t>(capacity), "%s", why);
    GlApi::Close();

    return false;
}

static bool OpenWindow(HWND& created, HDC& device)
{
    created = CreateWindowA(WINDOW_CLASS, WINDOW_CLASS, WS_POPUP, 0, 0, 8, 8, nullptr, nullptr, GetModuleHandleA(nullptr), nullptr);

    if (created == nullptr) return false;

    device = GetDC(created);

    PIXELFORMATDESCRIPTOR format = {};

    format.nSize = sizeof(format);
    format.nVersion = 1;
    format.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    format.iPixelType = PFD_TYPE_RGBA;
    format.cColorBits = 32;

    const int chosen = ChoosePixelFormat(device, &format);

    return chosen != 0 && SetPixelFormat(device, chosen, &format);
}

bool GlApi::Open(char* description, int capacity)
{
    WNDCLASSA type = {};

    type.lpfnWndProc = DefWindowProcA;
    type.hInstance = GetModuleHandleA(nullptr);
    type.lpszClassName = WINDOW_CLASS;
    type.style = CS_OWNDC;
    RegisterClassA(&type);

    if (!OpenWindow(window, deviceContext)) return Fail(description, capacity, "no window with an OpenGL pixel format");

    const HGLRC bootstrap = wglCreateContext(deviceContext);

    if (bootstrap == nullptr || !wglMakeCurrent(deviceContext, bootstrap)) return Fail(description, capacity, "no OpenGL context");

    if (Load(createContext, "wglCreateContextAttribsARB")) renderContext = createContext(deviceContext, nullptr, CONTEXT_ATTRIBUTES);

    wglMakeCurrent(nullptr, nullptr);
    wglDeleteContext(bootstrap);

    if (renderContext == nullptr || !wglMakeCurrent(deviceContext, renderContext)) return Fail(description, capacity, "the driver has no OpenGL 4.6");

    bool complete = true;

#define DM2Q_GL_LOAD(type, name) complete = Load(name, #name) && complete;
    DM2Q_GL_FUNCTIONS(DM2Q_GL_LOAD)
#undef DM2Q_GL_LOAD

    if (!complete) return Fail(description, capacity, "the driver lacks OpenGL 4.6 functions");

    std::snprintf(description, static_cast<std::size_t>(capacity), "%s, OpenGL %s", reinterpret_cast<const char*>(glGetString(GL_RENDERER)),
                  reinterpret_cast<const char*>(glGetString(GL_VERSION)));

    return true;
}

void GlApi::Close()
{
    wglMakeCurrent(nullptr, nullptr);

    if (renderContext != nullptr) wglDeleteContext(renderContext);
    if (deviceContext != nullptr) ReleaseDC(window, deviceContext);
    if (window != nullptr) DestroyWindow(window);

    renderContext = nullptr;
    deviceContext = nullptr;
    window = nullptr;
}

bool GlApi::OpenShared(GlApi::Shared& shared)
{
    shared = {};

    if (!OpenWindow(shared.window, shared.device)) return false;

    shared.context = createContext(shared.device, renderContext, CONTEXT_ATTRIBUTES);

    return shared.context != nullptr;
}

bool GlApi::MakeCurrent(const GlApi::Shared& shared)
{
    return wglMakeCurrent(shared.device, shared.context) != FALSE;
}

bool GlApi::HasExtension(const char* name)
{
    GLint count = 0;

    glGetIntegerv(GL_NUM_EXTENSIONS, &count);

    for (GLint index = 0; index < count; ++index)
    {
        if (std::strcmp(reinterpret_cast<const char*>(glGetStringi(GL_EXTENSIONS, static_cast<GLuint>(index))), name) == 0) return true;
    }

    return false;
}
