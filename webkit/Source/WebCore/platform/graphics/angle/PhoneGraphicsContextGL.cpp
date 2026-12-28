
#include "config.h"

#if ENABLE(WEBGL) && defined(METROSURF)

#include "ANGLEHeaders.h"
#include "ANGLEUtilities.h"
#include "GraphicsContextGLANGLE.h"
#include "PixelBuffer.h"

namespace WebCore {

static GCGLContext s_currentContext { nullptr };

GraphicsContextGLANGLE::~GraphicsContextGLANGLE()
{
    if (!m_contextObj)
        return;
    if (makeContextCurrent()) {
        if (m_texture)
            GL_DeleteTextures(1, &m_texture);
        if (m_multisampleColorBuffer)
            GL_DeleteRenderbuffers(1, &m_multisampleColorBuffer);
        if (m_multisampleDepthStencilBuffer)
            GL_DeleteRenderbuffers(1, &m_multisampleDepthStencilBuffer);
        if (m_multisampleFBO)
            GL_DeleteFramebuffers(1, &m_multisampleFBO);
        if (m_depthStencilBuffer)
            GL_DeleteRenderbuffers(1, &m_depthStencilBuffer);
        if (m_preserveDrawingBufferTexture)
            GL_DeleteTextures(1, &m_preserveDrawingBufferTexture);
        if (m_preserveDrawingBufferFBO)
            GL_DeleteFramebuffers(1, &m_preserveDrawingBufferFBO);
        if (m_fbo)
            GL_DeleteFramebuffers(1, &m_fbo);
        for (auto* image : m_eglImages.values())
            EGL_DestroyImageKHR(m_displayObj, image);
        for (auto* sync : m_eglSyncs.values())
            EGL_DestroySync(m_displayObj, sync);
    }
    EGL_MakeCurrent(m_displayObj, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    s_currentContext = nullptr;
    EGL_DestroyContext(m_displayObj, m_contextObj);
}

bool GraphicsContextGLANGLE::makeContextCurrent()
{
    if (s_currentContext == m_contextObj)
        return true;
    if (!EGL_MakeCurrent(m_displayObj, EGL_NO_SURFACE, EGL_NO_SURFACE, m_contextObj))
        return false;
    s_currentContext = m_contextObj;
    return true;
}

void GraphicsContextGLANGLE::checkGPUStatus()
{
}

void GraphicsContextGLANGLE::platformReleaseThreadResources()
{
}

RefPtr<GraphicsContextGL> createWebProcessGraphicsContextGL(const GraphicsContextGLAttributes&)
{
    return nullptr;
}

}

#endif
