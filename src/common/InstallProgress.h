#ifndef _INSTALL_PROGRESS_H_
#define _INSTALL_PROGRESS_H_

#include <SDL.h>

#include <cstddef>
#include <string>

// Installing a database blocks the main loop. This keeps the window alive in the meantime: pending
// events are collected (and handled once the main loop continues), and the title shows the
// progress.
class InstallProgress {
   public:
    InstallProgress(SDL_Window* window, size_t size) : window(window), size(size) {
        if (window) title = SDL_GetWindowTitle(window);
    }

    ~InstallProgress() {
        if (window) SDL_SetWindowTitle(window, title.c_str());
    }

    InstallProgress(const InstallProgress&) = delete;
    InstallProgress& operator=(const InstallProgress&) = delete;

    void Update(size_t bytesRead) {
        const Uint32 now = SDL_GetTicks();
        if (now - lastUpdate < UPDATE_INTERVAL_MSEC) return;
        lastUpdate = now;

        SDL_PumpEvents();

        if (window && size > 0) {
            const std::string progress =
                "installing... " + std::to_string((bytesRead * 100) / size) + "%";

            SDL_SetWindowTitle(window, progress.c_str());
        }
    }

   private:
    static constexpr Uint32 UPDATE_INTERVAL_MSEC = 50;

    SDL_Window* window;
    size_t size;

    std::string title;
    Uint32 lastUpdate{SDL_GetTicks()};
};

#endif  // _INSTALL_PROGRESS_H_
