// Plugin.cpp - the PluginSDK::Plugin subclass, the plugin info and the factory exports: forwards the host's
// callbacks to bp::App (host/App.h) and to the draw functions of ui/Ui.h.
// BP_TESTS_EXCLUDE: ImGui + the plugin SDK; not built into tests/.
//
// No C++ exception leaves the plugin: every entry runs inside Guard, the last line of defence (the draw
// functions catch at points where the ImGui stacks are balanced).
#include <imgui.h>
#include <imgui_internal.h>   // ImGuiContext::IO

#include "../../../../POEFixer/plugin_sdk/PluginSDK.h"
#include "lang_en.generated.h"   // the embedded English texts: once, after PluginSDK.h

#include "../ui/Ui.h"
#include "App.h"

namespace {

class BuildPlannerPlugin final : public PluginSDK::Plugin {
public:
    const char* GetName() const override { return "BuildPlanner"; }

    void OnEnable(bool /*gameAttached*/) override {
        // At the first enable the host has handed over the menu's context only (see Typing).
        if (!m_menuContext) m_menuContext = static_cast<ImGuiContext*>(ctx()->ImGuiContext);
        Guard([this] { m_app.Start(ctx(), DirectoryPath(), HostCompatible()); });
    }
    // Stops and joins the plugin's threads: hot reload unloads the DLL right after.
    void OnDisable() override {
        Guard([this] { m_app.Stop(); });
    }
    void SaveSettings() override {
        Guard([this] { m_app.SaveNow(); });
    }
    bool WantsOverlay() const override { return m_app.WantsOverlay(); }

    // Every frame, in the overlay's ImGui context (or the menu window's while no overlay runs).
    void DrawUI() override {
        if (!Bind()) return;
        Guard([this] {
            m_app.Pump(Typing());
            m_app.ReadOverlayFrame();
            bp::DrawTreeOverlay(m_app);
            // The order matters: the gear overlay resets and records its card's box (theme::HoverCardBox) on
            // every call, and the two after it keep their marks and cards off that box; the Gemcutting overlay
            // does the same with its own (theme::GemcutCardBox).
            bp::DrawGearOverlay(m_app);
            bp::DrawSkillsOverlay(m_app);
            bp::DrawGemcutOverlay(m_app);
            bp::DrawSkillsWindow(m_app);
        });
    }
    // In the settings window's ImGui context (a different one with "Separate menu window").
    void DrawSettings() override {
        if (!Bind()) return;
        m_menuContext = ImGui::GetCurrentContext();
        Guard([this] {
            m_app.Pump(Typing());
            bp::DrawSettingsPage(m_app);
        });
    }

private:
    bool Bind() const {
        if (!ctx()->ImGuiContext) return false;
        ImGui::SetCurrentContext(static_cast<ImGuiContext*>(ctx()->ImGuiContext));
        return true;
    }
    // Does the player type into a text field of POEFixer, this plugin's or any other? With a separate menu
    // window its text fields do not show in the io of the overlay's context DrawUI runs in, so the menu's
    // context is asked too (the host keeps that one for as long as the program runs). Which window is in
    // front is asked only while a field is active, and nothing at all while no hotkey is set.
    bool Typing() const {
        if (m_app.Config().skillsWindowHotkey <= 0) return false;
        const bool field = ImGui::GetIO().WantTextInput || (m_menuContext && m_menuContext->IO.WantTextInput);
        return bp::TypingBlocksHotkey(field, field && GameWindowInFront());
    }
    // The game's window itself: Game.IsForeground() counts the program's own windows as the game too.
    bool GameWindowInFront() const {
        const HWND game = ctx()->Game.GetGameWindow();
        return game && GetForegroundWindow() == game;
    }
    template <class F>
    static void Guard(F&& f) noexcept {
        try {
            f();
        } catch (...) {
        }
    }

    ImGuiContext* m_menuContext = nullptr;   // the context DrawSettings runs in
    bp::App m_app;                           // its destructor stops the threads too
};

} // namespace

extern "C" PLUGIN_API PluginSDK::Plugin* CreatePlugin() {
    try {
        return new BuildPlannerPlugin();
    } catch (...) {
        return nullptr;
    }
}
extern "C" PLUGIN_API void DestroyPlugin(PluginSDK::Plugin* p) { delete p; }

// The host checks this before CreatePlugin; the publish tool reads it.
POEFIXER_PLUGIN_INFO(
    "BuildPlanner",
    "Build Planner",
    "1.0.9",
    "POEFixer",
    "Shows a Path of Building build in the game: the next passive points on the tree, the recommended item on each equipment slot and the skills with their support gems.")
