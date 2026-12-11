#include "application.hpp"
#include "frame_capture.hpp"
#include "imgui.h"
#include "imgui_te_context.h"
#include "imgui_te_engine.h"
#include "imgui_te_ui.h"
#include "imshell/app.hpp"

#include <GLFW/glfw3.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <unistd.h>

// test registration, one function per area
void RegisterSidebarTests(ImGuiTestEngine* engine);
void RegisterAiPanelTests(ImGuiTestEngine* engine);
void RegisterCodeBlockTests(ImGuiTestEngine* engine);
void RegisterDocsShots(ImGuiTestEngine* engine);
void RegisterTableViewerTests(ImGuiTestEngine* engine);
void RegisterCsvEditorTests(ImGuiTestEngine* engine);
void RegisterTableRendererPerfTests(ImGuiTestEngine* engine);
void RegisterExcelTests(ImGuiTestEngine* engine);
void RegisterUpdateTests(ImGuiTestEngine* engine);
void RegisterGridKeyboardSelectTests(ImGuiTestEngine* engine);
void RegisterSessionTests(ImGuiTestEngine* engine);

int main(int argc, char** argv) {
    bool headless = false;
    const char* filter = nullptr;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "-nopause") == 0) {
            headless = true;
        } else if (std::strcmp(argv[i], "-run") == 0 && i + 1 < argc) {
            filter = argv[++i]; // e.g. -run "Docs/assistant-empty"
        }
    }

    std::string tempHome;
    // run against a throwaway ~/.dearsql: the real one carries the user's connections,
    // workspaces and license state (a full free tier fails the workspace test)
    if (std::getenv("DEARSQL_UI_TESTS_REAL_HOME") == nullptr) {
        const char* tmp = std::getenv("TMPDIR");
        std::string dir = std::string(tmp ? tmp : "/tmp") + "/dearsql_ui_tests_XXXXXX";
        if (mkdtemp(dir.data()) != nullptr) {
            setenv("HOME", dir.c_str(), 1);
            tempHome = dir;
        }
    }

    auto& app = Application::getInstance();
    if (!app.initialize()) {
        std::fprintf(stderr, "ui_tests: app failed to initialize\n");
        return 1;
    }

    ImGuiContext* ctx = ImGui::GetCurrentContext();
    if (ctx == nullptr) {
        std::fprintf(stderr, "ui_tests: no imgui context\n");
        return 1;
    }

    ImGuiTestEngine* engine = ImGuiTestEngine_CreateContext();
    ImGuiTestEngineIO& testIo = ImGuiTestEngine_GetIO(engine);
    testIo.ConfigVerboseLevel = ImGuiTestVerboseLevel_Info;
    testIo.ConfigVerboseLevelOnError = ImGuiTestVerboseLevel_Debug;
    testIo.ConfigRunSpeed = headless ? ImGuiTestRunSpeed_Fast : ImGuiTestRunSpeed_Normal;
    testIo.ConfigRestoreFocusAfterTests = false;
    testIo.ConfigLogToTTY = true; // otherwise failures never reach stdout

    // docs shots are captured with `screencapture -R`, which grabs whatever is on
    // screen in that rectangle -- float the window so it stays on top unfocused.
    // glfw window calls must happen on the main thread, not inside a test.
    if (filter != nullptr) {
        glfwSetWindowAttrib(app.getWindow(), GLFW_FLOATING, GLFW_TRUE);
        glfwFocusWindow(app.getWindow());
    }

    ImGuiTestEngine_Start(engine, ctx);

    RegisterSidebarTests(engine);
    RegisterAiPanelTests(engine);
    RegisterCodeBlockTests(engine);
    RegisterTableViewerTests(engine);
    RegisterCsvEditorTests(engine);
    RegisterTableRendererPerfTests(engine);
    RegisterExcelTests(engine);
    RegisterGridKeyboardSelectTests(engine);
    RegisterSessionTests(engine);
    RegisterUpdateTests(engine);
    RegisterDocsShots(engine);

    // DEARSQL_RECORD=out.mp4: a video of the run. the showcase (big tables) goes first and
    // starts the recording once its data is built
    if (std::getenv("DEARSQL_RECORD") != nullptr) {
        ImGui::GetIO().MouseDrawCursor = true;
        ImGuiTestEngine_QueueTests(engine, ImGuiTestGroup_Tests, "showcase");
    }

    if (headless) {
        // the filter is a substring match on name and category, not a path.
        // Docs entries only hold a state for screenshots, so skip them by default.
        ImGuiTestEngine_QueueTests(engine, ImGuiTestGroup_Tests,
                                   filter != nullptr ? filter : "all,-Docs");
    }

    // Drive the platform's own frame instead of hand-rolling one: on macOS the
    // frame is a Metal pass (drawable, encoder, backend NewFrame) that the app
    // owns, and renderFrame() is what calls renderMainUI().
    while (!glfwWindowShouldClose(app.getWindow())) {
        glfwPollEvents();
        app.shell().renderFrame();
        frame_capture::afterFrame(); // docs shots and videos: the frame drawn again offscreen
        ImGuiTestEngine_PostSwap(engine);

        if (headless && ImGuiTestEngine_IsTestQueueEmpty(engine)) {
            break;
        }
    }

    ImGuiTestEngine_Stop(engine);
    frame_capture::stopRecording(); // before cleanup: its fast exit would drop the tail of the
                                    // video

    ImGuiTestEngineResultSummary summary;
    ImGuiTestEngine_GetResultSummary(engine, &summary);
    std::printf("\n=== ui_tests ===\ntested: %d\npassed: %d\nfailed: %d\n", summary.CountTested,
                summary.CountSuccess, summary.CountTested - summary.CountSuccess);

    // cleanup() destroys the imgui context, which the engine requires to happen first
    app.cleanup();
    ImGuiTestEngine_DestroyContext(engine);
    if (!tempHome.empty()) {
        std::error_code ec;
        std::filesystem::remove_all(tempHome, ec);
    }

    return summary.CountTested != summary.CountSuccess ? 1 : 0;
}
