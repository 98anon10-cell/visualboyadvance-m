#include "wx/wayland.h"

#ifdef HAVE_WAYLAND_SUPPORT
#include <gdk/gdkwayland.h>

bool IsWayland() {
    return GDK_IS_WAYLAND_DISPLAY(gdk_display_get_default());
}
#endif // HAVE_WAYLAND_SUPPORT

#ifdef WAYLAND_MOVE_SUBSURFACE_BACKPORT
#include <wayland-egl.h>
#include <wx/glcanvas.h>
#include <wx/utils.h>

wl_subsurface* wxGLCanvasEGL::* private_ptr;

template <auto Ptr>
struct accessor {
    static int force_init;
};

template <auto Ptr>
int accessor<Ptr>::force_init = ((private_ptr = Ptr), 0);

template struct accessor<&wxGLCanvasEGL::m_wlSubsurface>;

void MoveWaylandSubsurface(wxGLCanvasEGL* win)
{
    if (!IsWayland()) return;

    // Check for 3.2.2 at runtime as well, because an app may have been
    // compiled against 3.2.0 or 3.2.1 but running with 3.2.2 after a distro
    // upgrade.
    auto&& wxver = wxGetLibraryVersionInfo();
    int &&major = wxver.GetMajor(), &&minor = wxver.GetMinor(), &&micro = wxver.GetMicro();

    if (!(major > 3 || (major == 3 && (minor > 2 || (minor == 2 && micro >= 2))))) {
        int x, y;
        gdk_window_get_origin(win->GTKGetDrawingWindow(), &x, &y);
        wl_subsurface_set_position(win->*private_ptr, x, y);
    }
}
#endif // WAYLAND_MOVE_SUBSURFACE_BACKPORT

#ifdef HAVE_WAYLAND_HDR
#include <cstring>
#include <map>

#include <wayland-client.h>
#include <gdk/gdkwayland.h>
#include <wx/glcanvas.h>

#include "color-management-v1-client-protocol.h"

// HDR (BT.2020 PQ) presentation for the OpenGL/EGL renderer via the compositor
// color-management protocol. Mesa does not expose
// EGL_EXT_gl_colorspace_bt2020_pq, so instead of asking EGL for a PQ surface we
// render PQ-encoded 10-bit content into the ordinary EGL surface and tag that
// surface's wl_surface as BT.2020 PQ through wp_color_manager_v1. The compositor
// (e.g. KWin) then treats the buffer as HDR.

namespace {

// One shared color manager for the process, bound on its own event queue so our
// roundtrips never dispatch (and reenter) GTK's default-queue handlers.
struct ColorManager {
    wl_display*          display   = nullptr;
    wl_event_queue*      queue     = nullptr;
    wp_color_manager_v1* manager   = nullptr;
    bool probed           = false;  // enumeration roundtrip completed
    bool feat_parametric  = false;
    bool tf_pq            = false;
    bool prim_bt2020      = false;
};

ColorManager& Cm() { static ColorManager cm; return cm; }

void CmIntent (void*, wp_color_manager_v1*, uint32_t) {}
void CmFeature(void* d, wp_color_manager_v1*, uint32_t feature) {
    if (feature == WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC)
        static_cast<ColorManager*>(d)->feat_parametric = true;
}
void CmTfNamed(void* d, wp_color_manager_v1*, uint32_t tf) {
    if (tf == WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ)
        static_cast<ColorManager*>(d)->tf_pq = true;
}
void CmPrimariesNamed(void* d, wp_color_manager_v1*, uint32_t primaries) {
    if (primaries == WP_COLOR_MANAGER_V1_PRIMARIES_BT2020)
        static_cast<ColorManager*>(d)->prim_bt2020 = true;
}
void CmDone(void*, wp_color_manager_v1*) {}

const wp_color_manager_v1_listener kCmListener = {
    CmIntent, CmFeature, CmTfNamed, CmPrimariesNamed, CmDone,
};

void RegGlobal(void* d, wl_registry* reg, uint32_t name,
               const char* iface, uint32_t version) {
    if (std::strcmp(iface, wp_color_manager_v1_interface.name) == 0) {
        auto* cm = static_cast<ColorManager*>(d);
        const uint32_t bind_ver = version < 1u ? version : 1u;
        cm->manager = static_cast<wp_color_manager_v1*>(
            wl_registry_bind(reg, name, &wp_color_manager_v1_interface, bind_ver));
    }
}
void RegGlobalRemove(void*, wl_registry*, uint32_t) {}
const wl_registry_listener kRegListener = { RegGlobal, RegGlobalRemove };

// Bind the manager and enumerate its capabilities exactly once.
bool EnsureColorManager() {
    ColorManager& cm = Cm();
    if (cm.probed)
        return cm.manager != nullptr;
    cm.probed = true;

    GdkDisplay* gd = gdk_display_get_default();
    if (!gd || !GDK_IS_WAYLAND_DISPLAY(gd))
        return false;
    cm.display = gdk_wayland_display_get_wl_display(gd);
    if (!cm.display)
        return false;

    cm.queue = wl_display_create_queue(cm.display);
    wl_registry* reg = wl_display_get_registry(cm.display);
    wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(reg), cm.queue);
    wl_registry_add_listener(reg, &kRegListener, &cm);
    wl_display_roundtrip_queue(cm.display, cm.queue);  // -> RegGlobal

    if (cm.manager) {
        wp_color_manager_v1_add_listener(cm.manager, &kCmListener, &cm);
        wl_display_roundtrip_queue(cm.display, cm.queue);  // -> supported_*/done
    }
    wl_registry_destroy(reg);
    return cm.manager != nullptr;
}

// Per-canvas color-management surface object, keyed by the GL canvas.
std::map<wxGLCanvasEGL*, wp_color_management_surface_v1*>& SurfaceMap() {
    static std::map<wxGLCanvasEGL*, wp_color_management_surface_v1*> m;
    return m;
}

// Reach the GL canvas's private wl_surface using the same legal explicit
// template-instantiation trick the subsurface backport above relies on.
wl_surface* wxGLCanvasEGL::* g_wlSurfacePtr = nullptr;
template <auto Ptr> struct SurfaceAccessor { static int force_init; };
template <auto Ptr> int SurfaceAccessor<Ptr>::force_init = ((g_wlSurfacePtr = Ptr), 0);
template struct SurfaceAccessor<&wxGLCanvasEGL::m_wlSurface>;

// Wait for an image description to become ready (or fail).
struct DescState { bool done = false; bool ready = false; };
void DescFailed(void* d, wp_image_description_v1*, uint32_t, const char*) {
    static_cast<DescState*>(d)->done = true;
}
void DescReady(void* d, wp_image_description_v1*, uint32_t) {
    auto* s = static_cast<DescState*>(d); s->done = true; s->ready = true;
}
const wp_image_description_v1_listener kDescListener = { DescFailed, DescReady };

}  // namespace

bool WaylandHdrPqSupported() {
    if (!IsWayland() || !EnsureColorManager())
        return false;
    const ColorManager& cm = Cm();
    return cm.feat_parametric && cm.tf_pq && cm.prim_bt2020;
}

bool WaylandSetSurfaceHdrPq(wxGLCanvasEGL* canvas,
                            float /*ref_white_nits*/, float /*peak_nits*/) {
    if (!canvas || !WaylandHdrPqSupported())
        return false;
    ColorManager& cm = Cm();
    wl_surface* wls = canvas->*g_wlSurfacePtr;
    if (!wls)
        return false;

    // Build a parametric BT.2020 + ST2084 PQ image description. tf + primaries
    // is a complete parameter set; luminance hints are intentionally omitted
    // (named PQ implies sane defaults and avoids invalid_luminance risk).
    wp_image_description_creator_params_v1* params =
        wp_color_manager_v1_create_parametric_creator(cm.manager);
    wp_image_description_creator_params_v1_set_tf_named(
        params, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ);
    wp_image_description_creator_params_v1_set_primaries_named(
        params, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);
    // create() consumes (destroys) the params object.
    wp_image_description_v1* desc =
        wp_image_description_creator_params_v1_create(params);

    DescState st;
    wp_image_description_v1_add_listener(desc, &kDescListener, &st);
    while (!st.done) {
        if (wl_display_roundtrip_queue(cm.display, cm.queue) < 0)
            break;
    }
    if (!st.ready) {
        wp_image_description_v1_destroy(desc);
        return false;
    }

    wp_color_management_surface_v1*& surf = SurfaceMap()[canvas];
    if (!surf) {
        // get_surface raises a protocol error if called twice for one
        // wl_surface, hence the one-per-canvas cache.
        surf = wp_color_manager_v1_get_surface(cm.manager, wls);
        wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(surf), cm.queue);
    }
    // Pending surface state; applied on the next wl_surface commit, which the
    // renderer's eglSwapBuffers performs. The compositor keeps its own
    // reference to the description, so we can drop ours immediately.
    wp_color_management_surface_v1_set_image_description(
        surf, desc, WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL);
    wp_image_description_v1_destroy(desc);
    wl_display_flush(cm.display);
    return true;
}

void WaylandClearSurfaceColor(wxGLCanvasEGL* canvas) {
    auto& m = SurfaceMap();
    auto it = m.find(canvas);
    if (it == m.end())
        return;
    if (it->second)
        wp_color_management_surface_v1_destroy(it->second);
    m.erase(it);
    if (Cm().display)
        wl_display_flush(Cm().display);
}
#endif // HAVE_WAYLAND_HDR
