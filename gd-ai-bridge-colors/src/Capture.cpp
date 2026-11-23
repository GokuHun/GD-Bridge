#include "Capture.hpp"
#include "Downscale.hpp"

#include <Geode/Geode.hpp>
#include <Geode/modify/CCEGLView.hpp>

using namespace geode::prelude;

namespace {
    struct State {
        bool pending = false;
        int framesLeft = 0;
        int maxWidth = 960;
        std::function<void()> done;
        std::optional<capture::Result> result;
    };
    State g;

    capture::Result grab(CCEGLView* view, int maxWidth) {
        capture::Result r;
        auto frame = view->getFrameSize();
        int w = static_cast<int>(frame.width), h = static_cast<int>(frame.height);
        if (w <= 0 || h <= 0) {
            r.error = "The game window has no size";
            return r;
        }

        std::vector<uint8_t> pixels(static_cast<size_t>(w) * h * 4);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadBuffer(GL_BACK);
        glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        if (glGetError() != GL_NO_ERROR) {
            r.error = "Reading the screen failed";
            return r;
        }

        auto img = capture::downscaleFlip(pixels.data(), w, h, maxWidth);
        r.ok = !img.rgb.empty();
        if (!r.ok) r.error = "The picture came out empty";
        r.width = img.width;
        r.height = img.height;
        r.sourceWidth = w;
        r.sourceHeight = h;
        r.rgb = std::move(img.rgb);
        return r;
    }
}

namespace capture {
    bool busy() {
        return g.pending;
    }

    void request(int maxWidth, int frames, std::function<void()> done) {
        g.pending = true;
        g.framesLeft = std::max(1, frames);
        g.maxWidth = maxWidth;
        g.done = std::move(done);
        g.result.reset();
    }

    std::optional<Result> take() {
        auto out = std::move(g.result);
        g.result.reset();
        return out;
    }

    void cancel() {
        if (g.pending) {
            g.pending = false;
            if (auto done = std::move(g.done)) done();
            g.done = nullptr;
        }
        g.result.reset();
    }
}

class $modify(CaptureView, CCEGLView) {
    void swapBuffers() {
        // The frame is fully drawn and not yet shown: this is exactly what is about to appear on screen.
        if (g.pending && --g.framesLeft <= 0) {
            g.pending = false;
            g.result = grab(this, g.maxWidth);
            if (auto done = std::move(g.done)) done();
            g.done = nullptr;
        }
        CCEGLView::swapBuffers();
    }
};
