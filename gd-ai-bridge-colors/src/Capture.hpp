#pragma once
#include <functional>
#include <optional>
#include <string>
#include <vector>

// Screenshots of what the game really shows on screen: the pixels are read from the screen buffer right
// before a frame is displayed. (Drawing the scene into a separate texture misses the level, because the game
// draws it through its own post-processing layer.)
namespace capture {
    struct Result {
        bool ok = false;
        std::string error;
        int width = 0, height = 0;              // size of the returned picture
        int sourceWidth = 0, sourceHeight = 0;  // size of the screen it was taken from
        std::vector<unsigned char> rgb;         // width * height * 3
    };

    bool busy();
    // Take the picture on the `frames`-th frame shown from now (so earlier changes have been drawn),
    // at most `maxWidth` pixels wide. `done` runs right after the picture is taken, or if it is cancelled.
    void request(int maxWidth, int frames, std::function<void()> done);
    // Nothing until the picture has been taken. Main thread only.
    std::optional<Result> take();
    void cancel();
}
