#include "config.hpp"
#include "imgui_te_context.h"
#include "imgui_te_engine.h"
#include "utils/app_update.hpp"
#include <atomic>
#include <string>
#include <thread>

void RegisterUpdateTests(ImGuiTestEngine* engine) {
    // the portable windows build: a check the user asks for reports what its request finds,
    // not what the last one found
    ImGuiTest* t = IM_REGISTER_TEST(engine, "Updates", "Portable check reports when it ends");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        static std::atomic_bool release;
        static std::string answer;
        const auto fetch = [] {
            while (!release)
                std::this_thread::yield();
            return answer;
        };
        const auto alert = [](const char* title) {
            return std::string("//") + title + "###imshell_alert";
        };
        const auto waitFor = [&](const std::string& item) {
            for (int i = 0; i < 300 && !ctx->ItemExists(item.c_str()); i++)
                ctx->Yield();
            ctx->Yield(2); // let it settle before a click
            return ctx->ItemExists(item.c_str());
        };

        // the startup check is still running when the user asks: nothing until it fails
        release = false;
        answer = "";
        AppUpdate::forcePortableForTests(fetch);
        AppUpdate::start();
        AppUpdate::check();
        ctx->Yield(5);
        IM_CHECK(!ctx->ItemExists((alert("Update Check Failed") + "/OK").c_str()));
        release = true;
        IM_CHECK(waitFor(alert("Update Check Failed") + "/OK"));
        ctx->ItemClick((alert("Update Check Failed") + "/OK").c_str());
        ctx->Yield(3);

        // this version: up to date, and nothing in the title bar
        answer = APP_VERSION;
        AppUpdate::check();
        IM_CHECK(waitFor(alert("Up to Date") + "/OK"));
        ctx->ItemClick((alert("Up to Date") + "/OK").c_str());
        ctx->Yield(3);
        IM_CHECK_EQ(AppUpdate::available(), std::string());

        // a newer one: the silent check finds it, then asking offers the download
        answer = "99.0.0";
        AppUpdate::forcePortableForTests(fetch);
        AppUpdate::start();
        for (int i = 0; i < 300 && AppUpdate::available().empty(); i++)
            ctx->Yield();
        IM_CHECK_EQ(AppUpdate::available(), std::string("99.0.0"));
        AppUpdate::check();
        IM_CHECK(waitFor(alert("Update Available") + "/Later"));
        ctx->ItemClick((alert("Update Available") + "/Later").c_str());
        ctx->Yield(3);

        AppUpdate::forcePortableForTests(fetch); // no update left in the title bar
        ctx->Yield();
    };
}
