#include "Host.h"

#include <X11/Xlib.h>
#include <X11/Xutil.h>

namespace {
struct WindowOutput {
    Display* display = nullptr;
    Window window = 0;
    GC brush = nullptr;

    bool start() noexcept {
        display = XOpenDisplay(nullptr);
        if (!display) {
            return false;
        }
        window = XCreateSimpleWindow(display,
                                     DefaultRootWindow(display),
                                     0,
                                     0,
                                     32,
                                     32,
                                     0,
                                     0,
                                     BlackPixel(display, DefaultScreen(display)));
        brush = XCreateGC(display, window, 0, nullptr);
        XMapWindow(display, window);
        return true;
    }

    bool emit(std::uint64_t value) const {
        const auto white = WhitePixel(display, DefaultScreen(display));
        const auto black = BlackPixel(display, DefaultScreen(display));
        const int x = static_cast<int>(value);
        XClearWindow(display, window);
        XSetForeground(display, brush, white);
        XFillRectangle(display, window, brush, x, 0, 1, 1);
        XImage* row = XGetImage(display, window, 0, 0, 32, 1, AllPlanes, ZPixmap);
        if (!row) {
            return false;
        }
        const bool drawn = XGetPixel(row, x, 0) == white && XGetPixel(row, 0, 0) == black;
        XDestroyImage(row);
        return drawn;
    }

    void stop() noexcept {
        XFreeGC(display, brush);
        XDestroyWindow(display, window);
        XCloseDisplay(display);
        display = nullptr;
    }
};
} // namespace

int main() {
    WindowOutput output;
    const int result = fixture::RunHost(output);
    return output.display == nullptr ? result : 5;
}
