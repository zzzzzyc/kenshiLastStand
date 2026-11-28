#include <Windows.h>
#include <objidl.h>
#include <algorithm>
#include <gdiplus.h>

#include <Debug.h>
#include <mygui/MyGUI_Gui.h>
#include <mygui/MyGUI_RenderManager.h>
#include <mygui/MyGUI_LayerManager.h>
#include <mygui/MyGUI_Widget.h>
#include <mygui/MyGUI_ImageBox.h>
#include <mygui/MyGUI_ITexture.h>
#include <mygui/MyGUI_RenderFormat.h>
#include <mygui/MyGUI_Colour.h>

#include "LastStandOverlay.h"

#include <vector>
#include <cstring>
#include <stdint.h>

struct LoadedFrame
{
    int width;
    int height;
    // Stored as 0xAARRGGBB (little-endian B, G, R, A) to match D3DFMT_A8R8G8B8 / MyGUI R8G8B8A8
    std::vector<uint32_t> pixels;

    LoadedFrame() : width(0), height(0) {}
};

static bool LoadPngFrame(const std::string& path, LoadedFrame& outFrame)
{
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, NULL, 0);
    if (wlen <= 0)
        wlen = MultiByteToWideChar(CP_ACP, 0, path.c_str(), -1, NULL, 0);
    if (wlen <= 0)
        return false;

    std::vector<wchar_t> wpath((size_t)wlen);
    if (MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &wpath[0], wlen) <= 0)
        MultiByteToWideChar(CP_ACP, 0, path.c_str(), -1, &wpath[0], wlen);

    Gdiplus::Bitmap bmp(&wpath[0]);
    if (bmp.GetLastStatus() != Gdiplus::Ok)
    {
        ErrorLog("LastStandOverlay: GDI+ failed to load PNG: " + path);
        return false;
    }

    int w = (int)bmp.GetWidth();
    int h = (int)bmp.GetHeight();
    if (w <= 0 || h <= 0)
        return false;

    Gdiplus::Rect rect(0, 0, w, h);
    Gdiplus::BitmapData bd;
    if (bmp.LockBits(&rect, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB, &bd) != Gdiplus::Ok)
    {
        ErrorLog("LastStandOverlay: GDI+ LockBits failed: " + path);
        return false;
    }

    outFrame.width = w;
    outFrame.height = h;
    outFrame.pixels.resize((size_t)w * (size_t)h);

    const uint8_t* scan0 = (const uint8_t*)bd.Scan0;
    for (int y = 0; y < h; ++y)
    {
        const uint32_t* row = (const uint32_t*)(scan0 + y * bd.Stride);
        for (int x = 0; x < w; ++x)
        {
            outFrame.pixels[(size_t)y * (size_t)w + (size_t)x] = row[x];
        }
    }

    bmp.UnlockBits(&bd);
    return true;
}

static uint32_t XorShift32(uint32_t& state)
{
    uint32_t x = state;
    if (x == 0) x = 0x6D2B79F5u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    state = x;
    return x;
}

static float NextRandFloat(uint32_t& state, float minVal, float maxVal)
{
    uint32_t r = XorShift32(state);
    float t = (float)(r & 0x00FFFFFFu) / (float)0x01000000u;
    return minVal + t * (maxVal - minVal);
}

static uint8_t ClampU8(float v)
{
    if (v <= 0.0f) return 0;
    if (v >= 255.0f) return 255;
    return (uint8_t)v;
}

static std::string PickOverlayLayer()
{
    MyGUI::LayerManager* lm = MyGUI::LayerManager::getInstancePtr();
    if (lm == NULL)
        return "Window";

    // Prefer Kenshi's native Fade layer (SharedLayer, Pick=false, sits above all HUD/Windows/ToolTips)
    const char* candidates[] = { "Fade", "FadeBusy", "Top", "Overlapped", "Window" };
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); ++i)
    {
        if (lm->isExist(candidates[i]))
            return candidates[i];
    }
    return "Window";
}

struct LastStandOverlay::Impl
{
    ULONG_PTR gdiplusToken;
    bool gdiplusStarted;
    bool initialized;

    LoadedFrame frames[3];
    bool hasPngFrames;
    int texWidth;
    int texHeight;

    MyGUI::Widget* blackWidget;
    MyGUI::ITexture* frameTex;
    MyGUI::ImageBox* frameWidget;

    int lastViewW;
    int lastViewH;

    bool active;
    bool imagesStarted;
    int lastStep;
    uint32_t rngState;

    Impl()
        : gdiplusToken(0)
        , gdiplusStarted(false)
        , initialized(false)
        , hasPngFrames(false)
        , texWidth(640)
        , texHeight(360)
        , blackWidget(NULL)
        , frameTex(NULL)
        , frameWidget(NULL)
        , lastViewW(-1)
        , lastViewH(-1)
        , active(false)
        , imagesStarted(false)
        , lastStep(-1)
        , rngState(0x13572468u)
    {
    }

    bool EnsureWidgets()
    {
        MyGUI::Gui* gui = MyGUI::Gui::getInstancePtr();
        MyGUI::RenderManager* rm = MyGUI::RenderManager::getInstancePtr();
        if (gui == NULL || rm == NULL)
            return false;

        const MyGUI::IntSize& view = rm->getViewSize();
        int vw = (view.width > 0) ? view.width : 1920;
        int vh = (view.height > 0) ? view.height : 1080;
        std::string layer = PickOverlayLayer();

        // Use Kenshi's built-in WhiteSkin tinted black instead of allocating a manual black texture
        if (blackWidget == NULL)
        {
            blackWidget = gui->createWidget<MyGUI::Widget>(
                "WhiteSkin",
                MyGUI::IntCoord(0, 0, vw, vh),
                MyGUI::Align::Stretch,
                layer,
                "LastStand_Blackout");
            if (blackWidget == NULL)
                return false;
            blackWidget->setColour(MyGUI::Colour(0.0f, 0.0f, 0.0f, 1.0f));
            blackWidget->setNeedMouseFocus(false);
            blackWidget->setNeedKeyFocus(false);
            blackWidget->setVisible(false);
            lastViewW = -1;
        }

        if (hasPngFrames)
        {
            if (frameTex == NULL)
            {
                frameTex = rm->createTexture("LastStand_FrameTex");
                if (frameTex != NULL)
                {
                    frameTex->createManual(
                        texWidth,
                        texHeight,
                        MyGUI::TextureUsage::Dynamic | MyGUI::TextureUsage::Write,
                        MyGUI::PixelFormat::R8G8B8A8);
                }
            }

            if (frameWidget == NULL && frameTex != NULL)
            {
                frameWidget = gui->createWidget<MyGUI::ImageBox>(
                    "ImageBox",
                    MyGUI::IntCoord(0, 0, vw, vh),
                    MyGUI::Align::Stretch,
                    layer,
                    "LastStand_FrameWidget");
                if (frameWidget != NULL)
                {
                    frameWidget->setImageTexture("LastStand_FrameTex");
                    frameWidget->setImageCoord(MyGUI::IntCoord(0, 0, texWidth, texHeight));
                    frameWidget->setImageTile(MyGUI::IntSize(texWidth, texHeight));
                    frameWidget->setNeedMouseFocus(false);
                    frameWidget->setNeedKeyFocus(false);
                    frameWidget->setVisible(false);
                    lastViewW = -1;
                }
            }
        }

        SyncLayoutIfResized(vw, vh);
        return true;
    }

    void SyncLayoutIfResized(int vw, int vh)
    {
        if (vw <= 0 || vh <= 0)
            return;
        if (vw == lastViewW && vh == lastViewH)
            return;

        lastViewW = vw;
        lastViewH = vh;

        if (blackWidget != NULL)
            blackWidget->setCoord(0, 0, vw, vh);

        if (frameWidget != NULL && texWidth > 0 && texHeight > 0)
        {
            // Cover-fill the viewport cleanly so there are no letterbox seams during single-pass fade-out
            float scaleX = (float)vw / (float)texWidth;
            float scaleY = (float)vh / (float)texHeight;
            float scale = (scaleX > scaleY) ? scaleX : scaleY;
            int drawW = (int)((float)texWidth * scale + 0.5f);
            int drawH = (int)((float)texHeight * scale + 0.5f);
            int drawX = (vw - drawW) / 2;
            int drawY = (vh - drawH) / 2;
            frameWidget->setCoord(drawX, drawY, drawW, drawH);
        }
    }

    void UploadFrameWithRandomRGB(int frameIdx)
    {
        if (frameTex == NULL)
            return;
        const LoadedFrame& src = frames[frameIdx % 3];
        if (src.pixels.empty() || src.width != texWidth || src.height != texHeight)
            return;

        // Subtle RGB jitter (very mild +/-4% channel scale and +/-1.5 bias)
        float rMult = NextRandFloat(rngState, 0.96f, 1.04f);
        float gMult = NextRandFloat(rngState, 0.96f, 1.04f);
        float bMult = NextRandFloat(rngState, 0.96f, 1.04f);
        float rBias = NextRandFloat(rngState, -1.5f, 1.5f);
        float gBias = NextRandFloat(rngState, -1.5f, 1.5f);
        float bBias = NextRandFloat(rngState, -1.5f, 1.5f);

        uint32_t* dst = (uint32_t*)frameTex->lock(MyGUI::TextureUsage::Write);
        if (dst == NULL)
            return;

        size_t count = src.pixels.size();
        for (size_t i = 0; i < count; ++i)
        {
            uint32_t px = src.pixels[i];
            uint8_t a = (uint8_t)((px >> 24) & 0xFFu);
            uint8_t r = (uint8_t)((px >> 16) & 0xFFu);
            uint8_t g = (uint8_t)((px >> 8) & 0xFFu);
            uint8_t b = (uint8_t)(px & 0xFFu);

            uint8_t nr = ClampU8((float)r * rMult + rBias);
            uint8_t ng = ClampU8((float)g * gMult + gBias);
            uint8_t nb = ClampU8((float)b * bMult + bBias);

            // PixelFormat::R8G8B8A8 on D3D/Ogre expects 0xAARRGGBB (little-endian B, G, R, A)
            dst[i] = ((uint32_t)a << 24) | ((uint32_t)nr << 16) | ((uint32_t)ng << 8) | (uint32_t)nb;
        }

        frameTex->unlock();
    }
};

LastStandOverlay::LastStandOverlay()
{
    m_impl = new Impl();
}

LastStandOverlay::~LastStandOverlay()
{
    Shutdown();
    delete m_impl;
    m_impl = NULL;
}

bool LastStandOverlay::Init(const std::string& assetsDir)
{
    if (m_impl->initialized)
        return true;

    Gdiplus::GdiplusStartupInput gsi;
    if (Gdiplus::GdiplusStartup(&m_impl->gdiplusToken, &gsi, NULL) == Gdiplus::Ok)
        m_impl->gdiplusStarted = true;
    else
        ErrorLog("LastStandOverlay: GdiplusStartup failed.");

    std::string sep = (!assetsDir.empty() && (assetsDir[assetsDir.size() - 1] == '\\' || assetsDir[assetsDir.size() - 1] == '/')) ? "" : "\\";
    bool ok = true;
    ok &= LoadPngFrame(assetsDir + sep + "laststand1.png", m_impl->frames[0]);
    ok &= LoadPngFrame(assetsDir + sep + "laststand2.png", m_impl->frames[1]);
    ok &= LoadPngFrame(assetsDir + sep + "laststand3.png", m_impl->frames[2]);

    if (m_impl->frames[0].width > 0 && m_impl->frames[0].height > 0)
    {
        m_impl->texWidth = m_impl->frames[0].width;
        m_impl->texHeight = m_impl->frames[0].height;
        m_impl->hasPngFrames = true;
    }

    m_impl->rngState = GetTickCount() ^ 0x9E3779B9u;
    m_impl->initialized = true;
    DebugLog(std::string("LastStandOverlay initialized (pngs ok=") + (ok ? "true" : "false") + ")");
    return ok;
}

void LastStandOverlay::Shutdown()
{
    if (m_impl == NULL)
        return;

    if (m_impl->gdiplusStarted)
    {
        Gdiplus::GdiplusShutdown(m_impl->gdiplusToken);
        m_impl->gdiplusStarted = false;
    }

    m_impl->initialized = false;
}

void LastStandOverlay::Start()
{
    if (!m_impl->initialized)
        return;
    if (!m_impl->EnsureWidgets())
        return;

    m_impl->rngState ^= GetTickCount();
    m_impl->active = true;
    m_impl->imagesStarted = false;
    m_impl->lastStep = -1;

    // Pure black screen first for 0.0s .. 2.0s; artwork stays hidden until +2.0s
    m_impl->blackWidget->setAlpha(1.0f);
    m_impl->blackWidget->setVisible(true);
    if (m_impl->frameWidget != NULL)
    {
        m_impl->frameWidget->setAlpha(1.0f);
        m_impl->frameWidget->setVisible(false);
    }

    MyGUI::LayerManager* lm = MyGUI::LayerManager::getInstancePtr();
    if (lm != NULL)
    {
        lm->upLayerItem(m_impl->blackWidget);
        if (m_impl->frameWidget != NULL)
            lm->upLayerItem(m_impl->frameWidget);
    }
}

bool LastStandOverlay::Update(float elapsedSec)
{
    if (!m_impl->active)
        return false;

    if (m_impl->blackWidget == NULL)
    {
        m_impl->active = false;
        return false;
    }

    MyGUI::RenderManager* rm = MyGUI::RenderManager::getInstancePtr();
    if (rm != NULL)
    {
        const MyGUI::IntSize& view = rm->getViewSize();
        m_impl->SyncLayoutIfResized(view.width, view.height);
    }

    bool canShowArt = (m_impl->hasPngFrames && m_impl->frameWidget != NULL && m_impl->frameTex != NULL);

    if (elapsedSec < 2.0f)
    {
        // Phase 1: Pure black screen before drone + 8fps frames start at +2.0s
        m_impl->blackWidget->setAlpha(1.0f);
        m_impl->blackWidget->setVisible(true);
        if (m_impl->frameWidget != NULL)
            m_impl->frameWidget->setVisible(false);
        return true;
    }
    else if (elapsedSec < 6.7f)
    {
        // Phase 2: 8 FPS cycling of the 3 images, fading in smoothly from pure black over 2.0s .. 3.0s
        if (canShowArt)
        {
            int step = (int)((elapsedSec - 2.0f) * 8.0f);
            if (step < 0) step = 0;
            if (step != m_impl->lastStep)
            {
                m_impl->lastStep = step;
                m_impl->UploadFrameWithRandomRGB(step % 3);
            }

            if (!m_impl->imagesStarted)
            {
                m_impl->imagesStarted = true;
                m_impl->frameWidget->setVisible(true);
            }

            if (elapsedSec < 3.0f)
            {
                // Keep opaque black backdrop behind artwork during 1s fade-in so live world stays hidden
                float inT = (elapsedSec - 2.0f) / 1.0f;
                if (inT < 0.0f) inT = 0.0f;
                if (inT > 1.0f) inT = 1.0f;
                float inAlpha = inT * inT * (3.0f - 2.0f * inT);

                m_impl->blackWidget->setAlpha(1.0f);
                m_impl->blackWidget->setVisible(true);
                m_impl->frameWidget->setAlpha(inAlpha);
            }
            else
            {
                // Artwork is at 100% opacity -> hide black backdrop so fade-out at 6.7s is single-pass
                m_impl->frameWidget->setAlpha(1.0f);
                m_impl->blackWidget->setVisible(false);
            }
        }
        else
        {
            m_impl->blackWidget->setAlpha(1.0f);
            m_impl->blackWidget->setVisible(true);
        }
        return true;
    }
    else if (elapsedSec < 10.7f)
    {
        // Phase 3: Freeze on the exact frame active at 6.7s and fade out cleanly in one pass over 4.0s
        if (canShowArt && !m_impl->imagesStarted)
        {
            m_impl->imagesStarted = true;
            m_impl->UploadFrameWithRandomRGB(0);
            m_impl->frameWidget->setVisible(true);
            m_impl->blackWidget->setVisible(false);
        }

        float fade = 1.0f - (elapsedSec - 6.7f) / 4.0f;
        if (fade < 0.0f) fade = 0.0f;
        if (fade > 1.0f) fade = 1.0f;

        if (canShowArt)
            m_impl->frameWidget->setAlpha(fade);
        else
            m_impl->blackWidget->setAlpha(fade);
        return true;
    }
    else
    {
        Stop();
        return false;
    }
}

void LastStandOverlay::Stop()
{
    m_impl->active = false;
    m_impl->imagesStarted = false;
    if (m_impl->blackWidget != NULL)
        m_impl->blackWidget->setVisible(false);
    if (m_impl->frameWidget != NULL)
        m_impl->frameWidget->setVisible(false);
}
