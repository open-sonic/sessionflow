#include "core/utf8_path.hpp"
#include "core/version.hpp"
#include "engine/audio_io.hpp"
#include "engine/engine.hpp"
#include "engine/time_map.hpp"
#include "media/audio_file.hpp"

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_sdlrenderer3.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace
{

// Navy from brand/tokens.json.
constexpr Uint8 s_background[] = {0x07, 0x20, 0x59};

// ImGui resolves hover and layout one frame after the input that changed them, so a single
// frame per event would leave the window one step behind.
constexpr int s_framesAfterInput = 3;

// The native API per platform. OpenGL on Linux because SDL's Vulkan renderer is the newest
// and least tested, and GL works on every desktop driver.
#if defined(_WIN32)
constexpr const char* s_rendererDriver = "direct3d11";
#elif defined(__APPLE__)
constexpr const char* s_rendererDriver = "metal";
#else
constexpr const char* s_rendererDriver = "opengl";
#endif

constexpr std::size_t s_channelCount = 2;
// One track for now, the audio thread alone keeps up with it.
constexpr std::size_t s_graphWorkers = 0;

struct App
{
    SDL_Renderer* renderer = nullptr;
    std::string_view version;
    bool drawing = false;
    sessionflow::Engine engine{s_channelCount, s_graphWorkers};
    sessionflow::AudioIo audio;
    std::string playbackError;
};

// Plays file from the timeline start on the default output, at the file's sample rate.
void startPlayback(App& app, const std::filesystem::path& file)
{
    using namespace sessionflow;
    const std::optional<AudioFileReader> reader = AudioFileReader::open(file);
    if (!reader)
    {
        app.playbackError = "can't read " + toUtf8(file);
        return;
    }
    const AudioStreamConfig config{.sampleRate = static_cast<unsigned int>(reader->sampleRate())};
    const std::optional<AudioStreamInfo> stream = app.audio.start(config, app.engine);
    if (!stream)
    {
        app.playbackError = app.audio.lastError();
        spdlog::error("audio stream failed: {}", app.playbackError);
        return;
    }
    spdlog::info("audio {} on {}, {} Hz, {} frames", stream->api, stream->outputDeviceName, stream->sampleRate,
                 stream->bufferFrames);
    Project project;
    const TimeMap timeMap(project.tempoMap, reader->sampleRate());
    const auto length = static_cast<TickCount>(std::ceil(timeMap.ticksAt(static_cast<double>(reader->frameCount()))));
    Track track{.name = toUtf8(file.filename())};
    track.clips =
        std::move(track.clips).push_back(AudioClip{.position = 0, .length = length, .filePath = toUtf8(file)});
    app.engine.setProject(addTrack(project, track));
    if (!app.engine.unplayableFiles().empty())
    {
        app.playbackError = "can't play " + toUtf8(file);
    }
}

void drawTransport(App& app)
{
    using namespace sessionflow;
    ImGui::Begin("Transport");
    if (!app.playbackError.empty())
    {
        ImGui::TextUnformatted(app.playbackError.c_str());
    }
    else if (!app.audio.isRunning())
    {
        ImGui::TextUnformatted("Start with an audio file to play it");
    }
    else
    {
        Transport& transport = app.engine.transport();
        if (ImGui::Button("Play"))
        {
            transport.play();
        }
        ImGui::SameLine();
        if (ImGui::Button("Stop"))
        {
            transport.stop();
            transport.locate(0);
        }
        ImGui::SameLine();
        ImGui::Text("%lld", static_cast<long long>(transport.displayPosition()));
    }
    ImGui::End();
}

SDL_Renderer* createRenderer(SDL_Window* window)
{
    if (SDL_Renderer* renderer = SDL_CreateRenderer(window, s_rendererDriver))
    {
        return renderer;
    }
    spdlog::warn("{} renderer unavailable, using SDL's default: {}", s_rendererDriver, SDL_GetError());
    return SDL_CreateRenderer(window, nullptr);
}

void drawFrame(App& app)
{
    // The expose watch below can fire while a frame is presenting.
    if (app.drawing)
    {
        return;
    }
    app.drawing = true;

    ImGui_ImplSDLRenderer3_NewFrame();
    ImGui_ImplSDL3_NewFrame();
    ImGui::NewFrame();
    // Passthru keeps the empty center see-through, so the window background shows behind panels.
    ImGui::DockSpaceOverViewport(0, nullptr, ImGuiDockNodeFlags_PassthruCentralNode);

    ImGui::Begin("Sessionflow");
    ImGui::Text("Version %.*s", static_cast<int>(app.version.size()), app.version.data());
    ImGui::End();
    drawTransport(app);

    ImGui::Render();
    SDL_SetRenderDrawColor(app.renderer, s_background[0], s_background[1], s_background[2], SDL_ALPHA_OPAQUE);
    SDL_RenderClear(app.renderer);
    ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), app.renderer);
    SDL_RenderPresent(app.renderer);

    app.drawing = false;
}

// While the user drags a window edge, Windows and macOS run their own modal loop and the main
// loop stalls until the mouse is released. SDL still hands expose events to watchers, so the
// window keeps redrawing at its new size.
bool SDLCALL redrawOnExpose(void* userData, SDL_Event* event)
{
    if (event->type == SDL_EVENT_WINDOW_EXPOSED)
    {
        drawFrame(*static_cast<App*>(userData));
    }
    return true;
}

} // namespace

int main(int argc, char** argv)
{
    App app;
    app.version = sessionflow::version();
    spdlog::info("sessionflow {}", app.version);

    if (!SDL_Init(SDL_INIT_VIDEO))
    {
        spdlog::error("SDL_Init failed: {}", SDL_GetError());
        return 1;
    }

    SDL_Window* window =
        SDL_CreateWindow("Sessionflow", 1280, 800, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    app.renderer = window != nullptr ? createRenderer(window) : nullptr;
    if (app.renderer == nullptr)
    {
        spdlog::error("window creation failed: {}", SDL_GetError());
        SDL_Quit();
        return 1;
    }
    spdlog::info("renderer {}", SDL_GetRendererName(app.renderer));
    SDL_SetRenderVSync(app.renderer, 1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    ImGui_ImplSDL3_InitForSDLRenderer(window, app.renderer);
    ImGui_ImplSDLRenderer3_Init(app.renderer);
    SDL_AddEventWatch(redrawOnExpose, &app);
    if (argc > 1)
    {
        // SDL hands argv over as UTF-8 on every platform.
        startPlayback(app, sessionflow::fromUtf8(argv[1]));
    }

    bool running = true;
    int framesToDraw = s_framesAfterInput;
    while (running)
    {
        // Blocks while nothing changed, so an idle window costs no CPU or GPU.
        SDL_Event event;
        const bool hasEvent = framesToDraw > 0 ? SDL_PollEvent(&event) : SDL_WaitEvent(&event);
        if (hasEvent)
        {
            do
            {
                ImGui_ImplSDL3_ProcessEvent(&event);
                if (event.type == SDL_EVENT_QUIT)
                {
                    running = false;
                }
            } while (SDL_PollEvent(&event));
            framesToDraw = s_framesAfterInput;
        }
        if (app.audio.isRunning())
        {
            app.audio.poll();
            app.engine.collect();
            // The playhead moves without input, so keep drawing while it plays.
            if (app.engine.transport().isPlayingForDisplay())
            {
                framesToDraw = std::max(framesToDraw, 1);
            }
        }
        if (framesToDraw == 0)
        {
            continue;
        }
        --framesToDraw;
        drawFrame(app);
    }

    app.audio.stop();
    SDL_RemoveEventWatch(redrawOnExpose, &app);
    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(app.renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
