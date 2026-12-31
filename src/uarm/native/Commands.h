#ifndef _CLI_UARM_COMMANDS_H_
#define _CLI_UARM_COMMANDS_H_

#include <SDL.h>

#include <functional>
#include <string>
#include <vector>

#include "MainLoop.h"
#include "Rotation.h"
#include "SdlAudioDriver.h"
#include "SoC.h"

namespace commands {
    struct Context {
        SoC* soc;
        MainLoop& mainLoop;
        SdlAudioDriver& audioDriver;
        Rotation rotation;
        SDL_Window* window;
    };

    void Register();
}  // namespace commands

#endif  // _CLI_UARM_COMMANDS_H_
