/*
 * glfw_attrib_wrapper.cpp — Deduplication wrapper for glfwSetWindowAttrib
 *
 * ImGui's GLFW backend re-applies window attributes through
 * glfwSetWindowAttrib(). GLFW unconditionally forwards every call to its
 * platform layer, even when the value is unchanged.
 *
 * This wrapper intercepts those calls (via the macro in glfw_attrib_wrapper.h)
 * and skips the platform call when the value hasn't changed.
 *
 * NOTE: this file must NOT include glfw_attrib_wrapper.h (which would
 * recursively macro-expand ::glfwSetWindowAttrib).  It uses the real GLFW API
 * directly.
 */

#include <GLFW/glfw3.h>
#include <unordered_map>

namespace {

struct AttribKey {
    GLFWwindow *window;
    int         attrib;

    bool operator==(const AttribKey &o) const {
        return window == o.window && attrib == o.attrib;
    }
};

struct AttribKeyHash {
    std::size_t operator()(const AttribKey &k) const {
        return reinterpret_cast<std::size_t>(k.window) ^
               (static_cast<std::size_t>(k.attrib) << 16);
    }
};

std::unordered_map<AttribKey, int, AttribKeyHash> g_cache;

} // anonymous namespace

void OverlayGlfwSetWindowAttrib(GLFWwindow *window, int attrib, int value)
{
    if (attrib == GLFW_MOUSE_PASSTHROUGH || attrib == GLFW_FLOATING) {
        const AttribKey key{window, attrib};
        const auto it = g_cache.find(key);
        if (it != g_cache.end() && it->second == value) {
            return;
        }
        g_cache[key] = value;
    }

    ::glfwSetWindowAttrib(window, attrib, value);
}
