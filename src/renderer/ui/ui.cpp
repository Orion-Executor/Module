#include "renderer/ui/ui.hpp"

#include "client/env/libs/drawing/drawing.hpp"
#include "core/diagnostics/log.hpp"
#include "core/emulator/emu_bridge.hpp"
#include "core/features/feature_gates.hpp"
#include "core/globals.hpp"
#include "core/module_info.hpp"
#include "core/scheduler/scheduler.hpp"
#include "core/updater/updater.hpp"
#include "renderer/anti_afk.hpp"
#include "renderer/graphics.hpp"

#include <Windows.h>

#include <commdlg.h>
#include <cpr/cpr.h>
#include <imgui/addons/imgui_notify.h>
#include <imgui/imgui.h>
#include <imgui/imgui_internal.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <sstream>
#include <thread>

std::deque<module::core::graphics::ui::ui_instruction_t> module::core::graphics::ui::ui_queue;
std::mutex module::core::graphics::ui::ui_queue_mutex;

namespace
{
constexpr int kSnapKeys = 512;
uint64_t g_keysDown[kSnapKeys / 64] = {};
uint64_t g_keysPressed[kSnapKeys / 64] = {};
uint64_t g_keysReleased[kSnapKeys / 64] = {};
uint64_t g_keysRepeated[kSnapKeys / 64] = {};
std::atomic<float> g_availX{0.f}, g_availY{0.f};
std::atomic<float> g_cursorX{0.f}, g_cursorY{0.f};
std::atomic<float> g_cursorScreenX{0.f}, g_cursorScreenY{0.f};
std::atomic<int> g_keyGeneration{0};
std::atomic<bool> g_mouseState[5][5]; // [kind][button]

bool bit_get(const uint64_t* bits, int key)
{
    if (key < 0 || key >= kSnapKeys)
        return false;
    return (bits[key / 64] >> (key % 64)) & 1u;
}

bool key_query(const uint64_t* bits, int key)
{
    // Torn reads across a snapshot are harmless: a key state is one bit and
    // the generation retry below settles the frame boundary.
    const int before = g_keyGeneration.load(std::memory_order_acquire);
    const bool v = bit_get(bits, key);
    const int after = g_keyGeneration.load(std::memory_order_acquire);
    if (before == after)
        return v;
    return bit_get(bits, key);
}
} // namespace

void module::core::graphics::ui::snapshot_lua_frame_state()
{
    using namespace ImGui;
    ImGuiIO& io = GetIO();
    uint64_t down[kSnapKeys / 64] = {};
    uint64_t repeated[kSnapKeys / 64] = {};
    int keyCount = ImGuiKey_COUNT;
    if (keyCount > kSnapKeys)
        keyCount = kSnapKeys;
    for (int i = 0; i < keyCount; ++i)
    {
        bool isDown = io.KeysDown[i];
        if (i < ImGuiKey_KeysData_SIZE)
            isDown = isDown || io.KeysData[i].Down;
        if (isDown)
            down[i / 64] |= 1ull << (i % 64);
        // Same repeat logic the ImGui API exposes (key-repeat delay/rate).
        if (ImGui::IsKeyPressed(i, true))
            repeated[i / 64] |= 1ull << (i % 64);
    }
    g_keyGeneration.fetch_add(1, std::memory_order_acq_rel);
    for (int i = 0; i < kSnapKeys / 64; ++i)
    {
        g_keysPressed[i] = down[i] & ~g_keysDown[i];
        g_keysReleased[i] = ~down[i] & g_keysDown[i];
        g_keysRepeated[i] = repeated[i];
        g_keysDown[i] = down[i];
    }
    g_keyGeneration.fetch_add(1, std::memory_order_acq_rel);
    for (int b = 0; b < 5; ++b)
    {
        g_mouseState[0][b].store(ImGui::IsMouseDown(b), std::memory_order_relaxed);
        g_mouseState[1][b].store(ImGui::IsMouseClicked(b), std::memory_order_relaxed);
        g_mouseState[2][b].store(ImGui::IsMouseReleased(b), std::memory_order_relaxed);
        g_mouseState[3][b].store(ImGui::IsMouseDoubleClicked(b), std::memory_order_relaxed);
        g_mouseState[4][b].store(ImGui::IsMouseDragging(b), std::memory_order_relaxed);
    }
}

void module::core::graphics::ui::snapshot_lua_window_state()
{
    using namespace ImGui;
    const ImVec2 avail = GetContentRegionAvail();
    const ImVec2 cursor = GetCursorPos();
    const ImVec2 screen = GetCursorScreenPos();
    g_availX.store(avail.x, std::memory_order_relaxed);
    g_availY.store(avail.y, std::memory_order_relaxed);
    g_cursorX.store(cursor.x, std::memory_order_relaxed);
    g_cursorY.store(cursor.y, std::memory_order_relaxed);
    g_cursorScreenX.store(screen.x, std::memory_order_relaxed);
    g_cursorScreenY.store(screen.y, std::memory_order_relaxed);
}

module::core::graphics::ui::TextureResolverFn module::core::graphics::ui::resolve_texture_ref = nullptr;

namespace
{
std::mutex g_popupMutex;
std::unordered_map<std::string, bool> g_popupOpen;
std::unordered_map<std::string, uint32_t> g_ids;
float g_styleColors[ImGuiCol_COUNT][4] = {};
std::unordered_map<std::string, std::string> g_payloads;
std::unordered_map<std::string, std::pair<float, float>> g_textSizes;
std::mutex g_itemMutex;
struct ItemState
{
    float minX = 0.f, minY = 0.f, maxX = 0.f, maxY = 0.f;
    uint8_t hover = 0, active = 0, clicked = 0, edited = 0, focused = 0, visible = 0;
    uint8_t activated = 0, deactivated = 0, deactivatedAfterEdit = 0, toggledOpen = 0;
};
std::unordered_map<std::string, std::vector<ItemState>> g_items;
struct WindowState
{
    bool focused = false;
    bool hovered = false;
    bool appearing = false;
    bool collapsed = false;
};
std::unordered_map<std::string, WindowState> g_windowState;
std::atomic<int> g_mouseCursor{0};
std::atomic<float> g_fontSize{0.f};
std::atomic<float> g_textLineHeight{0.f};
std::atomic<float> g_winPosX{0.f}, g_winPosY{0.f}, g_winW{0.f}, g_winH{0.f};
std::atomic<float> g_scrollX{0.f}, g_scrollY{0.f};
std::atomic<float> g_contentMaxX{0.f}, g_contentMaxY{0.f}, g_cursorStartX{0.f}, g_cursorStartY{0.f};
std::atomic<float> g_scrollMaxX{0.f}, g_scrollMaxY{0.f};
std::atomic<float> g_frameH{0.f}, g_frameHS{0.f}, g_textLineSpacing{0.f};
std::atomic<int> g_anyItem[3];
} // namespace

bool module::core::graphics::ui::lua_any_item(int which)
{
    if (which < 0 || which > 2)
        return false;
    return g_anyItem[which].load(std::memory_order_relaxed) != 0;
}

void module::core::graphics::ui::lua_frame_metrics(float& frameHeight, float& frameHeightSpacing,
                                                   float& textLineSpacing)
{
    frameHeight = g_frameH.load(std::memory_order_relaxed);
    frameHeightSpacing = g_frameHS.load(std::memory_order_relaxed);
    textLineSpacing = g_textLineSpacing.load(std::memory_order_relaxed);
}

void module::core::graphics::ui::lua_window_metrics(float& contentMaxX, float& contentMaxY, float& cursorStartX,
                                                    float& cursorStartY, float& scrollMaxX, float& scrollMaxY)
{
    contentMaxX = g_contentMaxX.load(std::memory_order_relaxed);
    contentMaxY = g_contentMaxY.load(std::memory_order_relaxed);
    cursorStartX = g_cursorStartX.load(std::memory_order_relaxed);
    cursorStartY = g_cursorStartY.load(std::memory_order_relaxed);
    scrollMaxX = g_scrollMaxX.load(std::memory_order_relaxed);
    scrollMaxY = g_scrollMaxY.load(std::memory_order_relaxed);
}

void module::core::graphics::ui::lua_window_pos(float& x, float& y)
{
    x = g_winPosX.load(std::memory_order_relaxed);
    y = g_winPosY.load(std::memory_order_relaxed);
}

void module::core::graphics::ui::lua_window_size(float& w, float& h)
{
    w = g_winW.load(std::memory_order_relaxed);
    h = g_winH.load(std::memory_order_relaxed);
}

void module::core::graphics::ui::lua_scroll_pos(float& x, float& y)
{
    x = g_scrollX.load(std::memory_order_relaxed);
    y = g_scrollY.load(std::memory_order_relaxed);
}

bool module::core::graphics::ui::lua_window_focused(const char* window)
{
    std::lock_guard<std::mutex> lock(g_itemMutex);
    auto it = window ? g_windowState.find(window) : g_windowState.end();
    return it != g_windowState.end() && it->second.focused;
}

bool module::core::graphics::ui::lua_window_hovered(const char* window)
{
    std::lock_guard<std::mutex> lock(g_itemMutex);
    auto it = window ? g_windowState.find(window) : g_windowState.end();
    return it != g_windowState.end() && it->second.hovered;
}

bool module::core::graphics::ui::lua_window_appearing(const char* window)
{
    std::lock_guard<std::mutex> lock(g_itemMutex);
    auto it = window ? g_windowState.find(window) : g_windowState.end();
    return it != g_windowState.end() && it->second.appearing;
}

bool module::core::graphics::ui::lua_window_collapsed(const char* window)
{
    std::lock_guard<std::mutex> lock(g_itemMutex);
    auto it = window ? g_windowState.find(window) : g_windowState.end();
    return it != g_windowState.end() && it->second.collapsed;
}

int module::core::graphics::ui::lua_mouse_cursor()
{
    return g_mouseCursor.load(std::memory_order_relaxed);
}

void module::core::graphics::ui::lua_item_rect(const char* window, int ordinal, float& minX, float& minY, float& maxX,
                                               float& maxY)
{
    minX = minY = maxX = maxY = 0.f;
    if (!window || ordinal < 1)
        return;
    std::lock_guard<std::mutex> lock(g_itemMutex);
    auto it = g_items.find(window);
    if (it == g_items.end() || ordinal > (int)it->second.size())
        return;
    const ItemState& r = it->second[ordinal - 1];
    minX = r.minX;
    minY = r.minY;
    maxX = r.maxX;
    maxY = r.maxY;
}

int module::core::graphics::ui::lua_item_flag(const char* window, int ordinal, int which)
{
    if (!window || ordinal < 1)
        return 0;
    std::lock_guard<std::mutex> lock(g_itemMutex);
    auto it = g_items.find(window);
    if (it == g_items.end() || ordinal > (int)it->second.size())
        return 0;
    const ItemState& r = it->second[ordinal - 1];
    switch (which)
    {
    case 0:
        return r.hover;
    case 1:
        return r.active;
    case 2:
        return r.clicked;
    case 3:
        return r.edited;
    case 4:
        return r.focused;
    case 5:
        return r.visible;
    case 6:
        return r.activated;
    case 7:
        return r.deactivated;
    case 8:
        return r.deactivatedAfterEdit;
    case 9:
        return r.toggledOpen;
    default:
        return 0;
    }
}

float module::core::graphics::ui::lua_font_size()
{
    return g_fontSize.load(std::memory_order_relaxed);
}

float module::core::graphics::ui::lua_text_line_height()
{
    return g_textLineHeight.load(std::memory_order_relaxed);
}

namespace
{
struct TableState
{
    int columnCount = 0;
    int currentColumn = -1;
    int rowIndex = -1;
    int columnFlags = 0;
    std::vector<std::string> columnNames;
    std::vector<int> columnFlagsList;
};
std::mutex g_tableStateMutex;
std::unordered_map<std::string, TableState> g_tableState;
TableState table_state_copy(const char* window)
{
    if (!window)
        return {};
    std::lock_guard<std::mutex> lock(g_tableStateMutex);
    auto it = g_tableState.find(window);
    return it == g_tableState.end() ? TableState{} : it->second;
}
} // namespace

int module::core::graphics::ui::lua_table_column_count(const char* window)
{
    return table_state_copy(window).columnCount;
}

int module::core::graphics::ui::lua_table_column_index(const char* window)
{
    return table_state_copy(window).currentColumn + 1;
}

int module::core::graphics::ui::lua_table_row_index(const char* window)
{
    return table_state_copy(window).rowIndex;
}

int module::core::graphics::ui::lua_table_column_flags(const char* window, int column)
{
    const TableState st = table_state_copy(window);
    if (column > 0 && column <= (int)st.columnFlagsList.size())
        return st.columnFlagsList[column - 1];
    return st.columnFlags;
}

int module::core::graphics::ui::lua_table_column_name(const char* window, int column, char* out, size_t outSize)
{
    if (!out || outSize == 0)
        return 0;
    out[0] = '\0';
    const TableState state = table_state_copy(window);
    if (column < 1 || column > (int)state.columnNames.size())
        return 0;
    const std::string& name = state.columnNames[column - 1];
    strncpy_s(out, outSize, name.c_str(), _TRUNCATE);
    return (int)name.size();
}

bool module::core::graphics::ui::lua_item_hovered(const char* window, int ordinal)
{
    return lua_item_flag(window, ordinal, 0) != 0;
}

bool module::core::graphics::ui::lua_popup_open(const char* name)
{
    if (!name)
        return false;
    std::lock_guard<std::mutex> lock(g_popupMutex);
    auto it = g_popupOpen.find(name);
    return it != g_popupOpen.end() && it->second;
}

uint32_t module::core::graphics::ui::lua_get_id(const char* name)
{
    if (!name)
        return 0;
    std::lock_guard<std::mutex> lock(g_popupMutex);
    auto it = g_ids.find(name);
    return it == g_ids.end() ? 0 : it->second;
}

bool module::core::graphics::ui::lua_text_size(const char* text, float& x, float& y)
{
    x = y = 0.f;
    if (!text)
        return false;
    std::lock_guard<std::mutex> lock(g_popupMutex);
    auto it = g_textSizes.find(text);
    if (it == g_textSizes.end())
        return false;
    x = it->second.first;
    y = it->second.second;
    return true;
}

bool module::core::graphics::ui::lua_drag_source_open(const char* window)
{
    if (!window)
        return false;
    std::lock_guard<std::mutex> lock(g_popupMutex);
    auto it = g_popupOpen.find(std::string("drag:") + window);
    return it != g_popupOpen.end() && it->second;
}

bool module::core::graphics::ui::lua_drag_target_open(const char* window)
{
    if (!window)
        return false;
    std::lock_guard<std::mutex> lock(g_popupMutex);
    auto it = g_popupOpen.find(std::string("target:") + window);
    return it != g_popupOpen.end() && it->second;
}

bool module::core::graphics::ui::lua_accept_payload(const char* type, char* out, size_t outSize)
{
    if (!type || !out || outSize == 0)
        return false;
    out[0] = '\0';
    std::lock_guard<std::mutex> lock(g_popupMutex);
    auto it = g_payloads.find(type);
    if (it == g_payloads.end())
        return false;
    strncpy_s(out, outSize, it->second.c_str(), _TRUNCATE);
    return true;
}

bool module::core::graphics::ui::lua_style_color(int index, float& r, float& g, float& b, float& a)
{
    r = g = b = a = 0.f;
    if (index < 0 || index >= ImGuiCol_COUNT)
        return false;
    std::lock_guard<std::mutex> lock(g_popupMutex);
    r = g_styleColors[index][0];
    g = g_styleColors[index][1];
    b = g_styleColors[index][2];
    a = g_styleColors[index][3];
    return true;
}

bool module::core::graphics::ui::lua_key_down(int key)
{
    return key_query(g_keysDown, key);
}

bool module::core::graphics::ui::lua_key_pressed(int key)
{
    return key_query(g_keysPressed, key);
}

bool module::core::graphics::ui::lua_key_released(int key)
{
    return key_query(g_keysReleased, key);
}

bool module::core::graphics::ui::lua_key_repeated(int key)
{
    return key_query(g_keysRepeated, key);
}

bool module::core::graphics::ui::lua_mouse_state(int kind, int button)
{
    if (kind < 0 || kind > 4 || button < 0 || button > 4)
        return false;
    return g_mouseState[kind][button].load(std::memory_order_relaxed);
}

void module::core::graphics::ui::lua_content_avail(float& x, float& y)
{
    x = g_availX.load(std::memory_order_relaxed);
    y = g_availY.load(std::memory_order_relaxed);
}

void module::core::graphics::ui::lua_cursor_pos(float& x, float& y)
{
    x = g_cursorX.load(std::memory_order_relaxed);
    y = g_cursorY.load(std::memory_order_relaxed);
}

void module::core::graphics::ui::lua_cursor_screen_pos(float& x, float& y)
{
    x = g_cursorScreenX.load(std::memory_order_relaxed);
    y = g_cursorScreenY.load(std::memory_order_relaxed);
}

static std::unordered_map<std::string, bool> checkbox_states;
static std::unordered_map<std::string, float> slider_states;
static std::unordered_map<std::string, int> combo_states;
static std::unordered_map<std::string, int> listbox_states;

std::vector<module::core::graphics::ui::editor_tab_t> module::core::graphics::ui::c_ui::editor_tabs;
int module::core::graphics::ui::c_ui::active_tab = 0;
int module::core::graphics::ui::c_ui::tab_counter = 0;
int module::core::graphics::ui::c_ui::current_script = 0;

static const char* script_labels[] = {"infinite_yield.lua",  "unc_check.lua", "vuln_test.lua",   "unnamed_esp.lua",
                                      "myriad.lua",          "sunc.lua",      "cobalt.lua",      "dex.lua",
                                      "executor_tester.lua", "debunc.lua",    "thoroughtest.lua"};

static const char* script_sources[] = {
    ("loadstring(game:HttpGet(\"https://raw.githubusercontent.com/EdgeIY/infiniteyield/master/source\"))()"),
    ("loadstring(game:HttpGet(\"https://raw.githubusercontent.com/unified-naming-convention/NamingStandard/refs/heads/"
     "main/UNCCheckEnv.lua\"))()"),
    ("loadstring(game:HttpGet(\"https://raw.githubusercontent.com/zryr/Vulnerability-Check/refs/heads/main/"
     "Script\"))()"),
    ("pcall(function() "
     "loadstring(game:HttpGet('https://raw.githubusercontent.com/ic3w0lf22/Unnamed-ESP/master/UnnamedESP.lua'))() "
     "end)"),
    ("loadstring(game:HttpGetAsync(\"https://github.com/Proton-Utilities/Myriad/releases/latest/download/"
     "myriad.luau\"))()"),
    ("getgenv().sUNCDebug = {[\"printcheckpoints\"] = false, [\"delaybetweentests\"] = 0, [\"printtesttimetaken\"] = "
     "false} loadstring(game:HttpGet(\"https://script.sunc.su/\"))()"),
    ("loadstring(game:HttpGet(\"https://raw.githubusercontent.com/Wortexios/CobaltSpy/refs/heads/main/Cobalt\"))()"),
    ("loadstring(game:HttpGet(\"https://raw.githubusercontent.com/infyiff/backup/main/dex.lua\"))()"),
    ("loadstring(game:HttpGet(\"https://raw.githubusercontent.com/GmilerlolYT/ExecutorTester/refs/heads/main/"
     "Hi\"))()"),
    ("loadstring(game:HttpGet(\"https://github.com/alyssagithub/debUNC/raw/main/debUNC.luau\"))()"),
    ("loadstring(game:HttpGet(\"https://thoroughtest.lol/script\"))()")};

namespace
{
constexpr size_t kMaxQueuedCallbacks = 512;
constexpr size_t kMaxQueuedToasts = 32;

std::mutex& callback_mutex()
{
    static std::mutex mutex;
    return mutex;
}

std::deque<std::function<void(lua_State*)>>& callback_queue()
{
    static std::deque<std::function<void(lua_State*)>> queue;
    return queue;
}

struct pending_toast_t
{
    std::string title;
    std::string content;
};

std::mutex& toast_mutex()
{
    static std::mutex mutex;
    return mutex;
}

std::deque<pending_toast_t>& toast_queue()
{
    static std::deque<pending_toast_t> queue;
    return queue;
}
} // namespace

void module::core::graphics::ui::c_ui::queue_callback(std::function<void(lua_State*)> callback)
{
    if (!callback)
        return;
    std::lock_guard<std::mutex> lock(callback_mutex());
    // Drop the oldest when the game thread is not draining, so a stalled
    // scheduler cannot grow this without bound.
    if (callback_queue().size() >= kMaxQueuedCallbacks)
        callback_queue().pop_front();
    callback_queue().push_back(std::move(callback));
}

void module::core::graphics::ui::c_ui::run_pending_callbacks(lua_State* L)
{
    std::deque<std::function<void(lua_State*)>> batch;
    {
        std::lock_guard<std::mutex> lock(callback_mutex());
        batch.swap(callback_queue());
    }

    if (!L)
        return;

    for (auto& callback : batch)
        callback(L);
}

void module::core::graphics::ui::c_ui::queue_toast(const std::string& title, const std::string& content)
{
    std::lock_guard<std::mutex> lock(toast_mutex());
    if (toast_queue().size() >= kMaxQueuedToasts)
        toast_queue().pop_front();
    toast_queue().push_back({title, content});
}

void module::core::graphics::ui::c_ui::flush_toasts()
{
    std::deque<pending_toast_t> batch;
    {
        std::lock_guard<std::mutex> lock(toast_mutex());
        batch.swap(toast_queue());
    }

    for (auto& toast : batch)
    {
        ImGuiToast entry(ImGuiToastType_Info, 5000);
        entry.set_title("%s", toast.title.c_str());
        entry.set_content("%s", toast.content.c_str());
        ImGui::InsertNotification(entry);
    }
}

void module::core::graphics::ui::c_ui::fire_callback_void(int ref)
{
    if (ref == LUA_NOREF || ref == LUA_REFNIL)
        return;
    queue_callback(
        [ref](lua_State* L)
        {
            lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
            if (!lua_isfunction(L, -1))
            {
                lua_pop(L, 1);
                return;
            }
            lua_pcall(L, 0, 0, 0);
        });
}

void module::core::graphics::ui::c_ui::fire_callback_bool(int ref, bool val)
{
    if (ref == LUA_NOREF || ref == LUA_REFNIL)
        return;
    queue_callback(
        [ref, val](lua_State* L)
        {
            lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
            if (!lua_isfunction(L, -1))
            {
                lua_pop(L, 1);
                return;
            }
            lua_pushboolean(L, val);
            lua_pcall(L, 1, 0, 0);
        });
}

void module::core::graphics::ui::c_ui::fire_callback_float(int ref, float val)
{
    if (ref == LUA_NOREF || ref == LUA_REFNIL)
        return;
    queue_callback(
        [ref, val](lua_State* L)
        {
            lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
            if (!lua_isfunction(L, -1))
            {
                lua_pop(L, 1);
                return;
            }
            lua_pushnumber(L, val);
            lua_pcall(L, 1, 0, 0);
        });
}

void module::core::graphics::ui::c_ui::fire_callback_str(int ref, const std::string& val)
{
    if (ref == LUA_NOREF || ref == LUA_REFNIL)
        return;
    queue_callback(
        [ref, val](lua_State* L)
        {
            lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
            if (!lua_isfunction(L, -1))
            {
                lua_pop(L, 1);
                return;
            }
            lua_pushstring(L, val.c_str());
            lua_pcall(L, 1, 0, 0);
        });
}

void module::core::graphics::ui::c_ui::fire_callback_int(int ref, int val)
{
    if (ref == LUA_NOREF || ref == LUA_REFNIL)
        return;
    queue_callback(
        [ref, val](lua_State* L)
        {
            lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
            if (!lua_isfunction(L, -1))
            {
                lua_pop(L, 1);
                return;
            }
            lua_pushinteger(L, val);
            lua_pcall(L, 1, 0, 0);
        });
}

void module::core::graphics::ui::c_ui::fire_callback_color(int ref, float r, float g, float b, float a)
{
    if (ref == LUA_NOREF || ref == LUA_REFNIL)
        return;
    queue_callback(
        [ref, r, g, b, a](lua_State* L)
        {
            lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
            if (!lua_isfunction(L, -1))
            {
                lua_pop(L, 1);
                return;
            }
            lua_pushnumber(L, r);
            lua_pushnumber(L, g);
            lua_pushnumber(L, b);
            lua_pushnumber(L, a);
            lua_pcall(L, 4, 0, 0);
        });
}

namespace
{
void apply_oled_lua_palette(TextEditor& editor)
{
    editor.SetLanguageDefinition(TextEditor::Lua());
    editor.SetShowWhitespaces(false);
    editor.SetTabSize(4);

    TextEditor::Palette pal = TextEditor::GetDarkPalette();
    pal[static_cast<int>(TextEditor::PaletteIndex::Default)] = IM_COL32(242, 244, 248, 255);     // #f2f4f8
    pal[static_cast<int>(TextEditor::PaletteIndex::Keyword)] = IM_COL32(255, 123, 114, 255);     // #ff7b72
    pal[static_cast<int>(TextEditor::PaletteIndex::Number)] = IM_COL32(227, 179, 65, 255);       // #e3b341
    pal[static_cast<int>(TextEditor::PaletteIndex::String)] = IM_COL32(121, 192, 255, 255);      // #79c0ff
    pal[static_cast<int>(TextEditor::PaletteIndex::CharLiteral)] = IM_COL32(121, 192, 255, 255); // #79c0ff
    pal[static_cast<int>(TextEditor::PaletteIndex::Punctuation)] = IM_COL32(139, 148, 158, 255); // #8b949e
    pal[static_cast<int>(TextEditor::PaletteIndex::Preprocessor)] = IM_COL32(210, 168, 255, 255);
    pal[static_cast<int>(TextEditor::PaletteIndex::Identifier)] = IM_COL32(242, 244, 248, 255);
    pal[static_cast<int>(TextEditor::PaletteIndex::KnownIdentifier)] = IM_COL32(210, 168, 255, 255); // #d2a8ff
    pal[static_cast<int>(TextEditor::PaletteIndex::PreprocIdentifier)] = IM_COL32(210, 168, 255, 255);
    pal[static_cast<int>(TextEditor::PaletteIndex::Comment)] = IM_COL32(90, 96, 107, 255);          // #5a606b
    pal[static_cast<int>(TextEditor::PaletteIndex::MultiLineComment)] = IM_COL32(90, 96, 107, 255); // #5a606b
    pal[static_cast<int>(TextEditor::PaletteIndex::Background)] = IM_COL32(0, 0, 0, 255);           // #000000
    pal[static_cast<int>(TextEditor::PaletteIndex::Cursor)] = IM_COL32(242, 244, 248, 255);
    pal[static_cast<int>(TextEditor::PaletteIndex::Selection)] = IM_COL32(88, 166, 255, 64);
    pal[static_cast<int>(TextEditor::PaletteIndex::ErrorMarker)] = IM_COL32(248, 81, 73, 180);
    pal[static_cast<int>(TextEditor::PaletteIndex::Breakpoint)] = IM_COL32(248, 81, 73, 128);
    pal[static_cast<int>(TextEditor::PaletteIndex::LineNumber)] = IM_COL32(90, 96, 107, 255); // #5a606b
    pal[static_cast<int>(TextEditor::PaletteIndex::CurrentLineFill)] = IM_COL32(17, 18, 20, 255);
    pal[static_cast<int>(TextEditor::PaletteIndex::CurrentLineFillInactive)] = IM_COL32(10, 10, 12, 255);
    pal[static_cast<int>(TextEditor::PaletteIndex::CurrentLineEdge)] = IM_COL32(30, 30, 34, 255);
    editor.SetPalette(pal);
}
} // namespace

void module::core::graphics::ui::c_ui::add_tab(const std::string& name, const std::string& content)
{
    tab_counter++;
    std::string tab_name = name.empty() ? ("Untitled " + std::to_string(tab_counter)) : name;
    editor_tabs.emplace_back(tab_name);
    apply_oled_lua_palette(editor_tabs.back().editor);
    if (!content.empty())
        editor_tabs.back().editor.SetText(content);
    active_tab = static_cast<int>(editor_tabs.size()) - 1;
}

void module::core::graphics::ui::c_ui::close_tab(int index)
{
    if (index < 0 || index >= (int)editor_tabs.size())
        return;
    if (editor_tabs.size() <= 1)
        return;
    editor_tabs.erase(editor_tabs.begin() + index);
    if (active_tab >= (int)editor_tabs.size())
        active_tab = (int)editor_tabs.size() - 1;
}

void module::core::graphics::ui::c_ui::initialize()
{
    add_tab("Untitled tab", "print(\"Orion ready\")");
}

static void execute_script(const std::string& src)
{
    if (src.empty())
        return;
    task_scheduler::RequestExecution(src);
}

// Begin* pairs return whether their End* may run; calling End* anyway
// corrupts the ImGui window stack. One replay of a window's instruction list
// runs per frame, so the stacks are reset in draw_lua_ui before each window.
namespace
{
std::vector<bool> g_menuOpen;
std::vector<bool> g_tableOpen;
std::vector<bool> g_popupOpenStack;
std::vector<bool> g_listBoxOpenStack;
std::vector<bool> g_comboOpenStack;
std::vector<bool> g_dragSourceStack;
std::vector<bool> g_dragTargetStack;
bool g_menuBarOpen = false;
bool g_mainMenuBarOpen = false;
} // namespace

static void render_instruction(module::core::graphics::ui::ui_instruction_t* inst, const std::string& window_name)
{
    using namespace ImGui;
    switch (inst->type)
    {
    case module::core::graphics::ui::ui_instruction_t::TEXT_COLORED:
    {
        TextColored(ImVec4(inst->color[0], inst->color[1], inst->color[2], inst->color[3]), ("%s"),
                    inst->text_content.c_str());
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TEXT_WRAPPED:
    {
        TextWrapped(("%s"), inst->text_content.c_str());
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TEXT_DISABLED:
    {
        TextDisabled(("%s"), inst->text_content.c_str());
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BULLET:
    {
        Bullet();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BULLET_TEXT:
    {
        BulletText(("%s"), inst->text_content.c_str());
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TEXT:
    {
        if (!inst->text_title.empty() && !inst->text_content.empty())
            Text((("%s %s")), inst->text_title.c_str(), inst->text_content.c_str());
        else if (!inst->text_content.empty())
            Text((("%s")), inst->text_content.c_str());
        else
            Text((("%s")), inst->text_title.c_str());
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BUTTON:
    {
        if (Button(inst->button_title.c_str()))
            module::core::graphics::ui::c_ui::fire_callback_void(inst->button_callback);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::CHECKBOX:
    {
        std::string id = window_name + ("/") + inst->checkbox_title;
        bool& s = checkbox_states[id];
        if (Checkbox(inst->checkbox_title.c_str(), &s))
            module::core::graphics::ui::c_ui::fire_callback_bool(inst->checkbox_callback, s);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::INPUT:
    {
        if (!inst->input_title.empty())
            Text((("%s")), inst->input_title.c_str());
        char buf[512];
        strncpy_s(buf, inst->input_text.c_str(), sizeof(buf) - 1);
        std::string label = (("##input") + std::to_string(reinterpret_cast<uintptr_t>(inst)));
        if (InputText(label.c_str(), buf, sizeof(buf), ImGuiInputTextFlags_EnterReturnsTrue))
        {
            inst->input_text = buf;
            module::core::graphics::ui::c_ui::fire_callback_str(inst->input_callback, inst->input_text);
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SLIDER:
    {
        std::string id = window_name + ("/") + inst->slider_title;
        float& v = slider_states[id];
        if (SliderFloat(inst->slider_title.c_str(), &v, inst->slider_min, inst->slider_max))
            module::core::graphics::ui::c_ui::fire_callback_float(inst->slider_callback, v);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::LISTBOX:
    {
        std::string id = window_name + ("/") + inst->listbox_title;
        if (!listbox_states.count(id))
            listbox_states[id] = inst->current_item - 1;
        int& sel = listbox_states[id];
        if (BeginListBox(inst->listbox_title.c_str(), ImVec2(200, 100)))
        {
            for (int i = 0; i < (int)inst->items.size(); i++)
            {
                if (Selectable(inst->items[i].c_str(), sel == i))
                {
                    sel = i;
                    module::core::graphics::ui::c_ui::fire_callback_int(inst->listbox_callback, sel + 1);
                }
                if (sel == i)
                    SetItemDefaultFocus();
            }
            EndListBox();
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::COMBO:
    {
        std::string id = window_name + ("/") + inst->combo_title;
        if (!combo_states.count(id))
            combo_states[id] = inst->current_item - 1;
        int& sel = combo_states[id];
        std::vector<const char*> items_c;
        for (auto& item : inst->items)
            items_c.push_back(item.c_str());
        if (!items_c.empty())
        {
            if (Combo(inst->combo_title.c_str(), &sel, items_c.data(), (int)items_c.size()))
                module::core::graphics::ui::c_ui::fire_callback_int(inst->combo_callback, sel + 1);
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::COLOR_EDIT3:
    {
        if (ColorEdit3(inst->text_title.c_str(), inst->color))
            module::core::graphics::ui::c_ui::fire_callback_color(inst->color_callback, inst->color[0], inst->color[1],
                                                                  inst->color[2], inst->color[3]);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::COLOR_PICKER3:
    {
        if (ColorPicker3(inst->text_title.c_str(), inst->color))
            module::core::graphics::ui::c_ui::fire_callback_color(inst->color_callback, inst->color[0], inst->color[1],
                                                                  inst->color[2], inst->color[3]);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TREE_NODE_EX:
    {
        if (TreeNodeEx(inst->treename_title.c_str(), inst->table_flags))
        {
            module::core::graphics::ui::c_ui::fire_callback_void(inst->treenode_callback);
            TreePop();
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::COLOR_PICKER:
    {
        if (ColorEdit4(inst->text_title.c_str(), inst->color))
            module::core::graphics::ui::c_ui::fire_callback_color(inst->color_callback, inst->color[0], inst->color[1],
                                                                  inst->color[2], inst->color[3]);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::PROGRESS_BAR:
    {
        std::string overlay = std::to_string((int)(inst->progress_value * 100)) + ("%");
        ProgressBar(inst->progress_value, ImVec2(-1, 0), overlay.c_str());
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SEPARATOR:
    {
        Separator();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SAME_LINE:
    {
        SameLine();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SPACING:
    {
        Spacing();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TREE_NODE:
    {
        if (TreeNode(inst->treename_title.c_str()))
        {
            module::core::graphics::ui::c_ui::fire_callback_void(inst->treenode_callback);
            TreePop();
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TOOLTIP:
    {
        if (IsItemHovered())
        {
            BeginTooltip();
            Text(("%s"), inst->tooltip_text.c_str());
            EndTooltip();
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::COLUMNS:
    {
        Columns(inst->columns_count);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::NEXT_COLUMN:
    {
        NextColumn();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SELECTABLE:
    {
        if (Selectable(inst->selectable_title.c_str(), inst->selectable_selected,
                       (ImGuiSelectableFlags)inst->selectable_flags))
            module::core::graphics::ui::c_ui::fire_callback_void(inst->selectable_callback);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SET_CURSOR_POS:
    {
        SetCursorPos(ImVec2(inst->window_pos[0], inst->window_pos[1]));
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SET_SCROLL_X:
    {
        SetScrollX(inst->float_value);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SET_SCROLL_Y:
    {
        SetScrollY(inst->float_value);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::IMAGE:
    case module::core::graphics::ui::ui_instruction_t::IMAGE_BUTTON:
    {
        void* tex = module::core::graphics::ui::resolve_texture_ref
                        ? module::core::graphics::ui::resolve_texture_ref(Shared::ExploitThread, inst->texture_ref)
                        : nullptr;
        if (!tex)
            break;
        const ImVec2 size(inst->image_size[0], inst->image_size[1]);
        const ImVec2 uv0(inst->uv0[0], inst->uv0[1]);
        const ImVec2 uv1(inst->uv1[0], inst->uv1[1]);
        const ImVec4 tint(inst->tint[0], inst->tint[1], inst->tint[2], inst->tint[3]);
        const ImVec4 border(inst->border[0], inst->border[1], inst->border[2], inst->border[3]);
        if (inst->type == module::core::graphics::ui::ui_instruction_t::IMAGE)
        {
            Image(reinterpret_cast<ImTextureID>(tex), size, uv0, uv1, tint, border);
        }
        else if (ImageButton(reinterpret_cast<ImTextureID>(tex), size, uv0, uv1, -1, border, tint))
        {
            module::core::graphics::ui::c_ui::fire_callback_void(inst->button_callback);
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SMALL_BUTTON:
    {
        if (SmallButton(inst->button_title.c_str()))
            module::core::graphics::ui::c_ui::fire_callback_void(inst->button_callback);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::ARROW_BUTTON:
    {
        ArrowButton(inst->menu_title.c_str(), (ImGuiDir)inst->style_index);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::INVISIBLE_BUTTON:
    {
        if (InvisibleButton(inst->child_id.c_str(), ImVec2(inst->image_size[0], inst->image_size[1])))
            module::core::graphics::ui::c_ui::fire_callback_void(inst->button_callback);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SET_ITEM_TOOLTIP:
    {
        if (IsItemHovered())
        {
            BeginTooltip();
            TextUnformatted(inst->tooltip_text.c_str());
            EndTooltip();
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TABLE_SET_BG_COLOR:
    {
        TableSetBgColor((ImGuiTableBgTarget)inst->table_flags,
                        GetColorU32(ImVec4(inst->color[0], inst->color[1], inst->color[2], inst->color[3])),
                        inst->columns_count);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TABLE_SET_COLUMN_ENABLED:
    {
        TableSetColumnEnabled(inst->columns_count, inst->window_flag);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TABLE_HEADER:
    {
        TableHeader(inst->menu_title.c_str());
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TABLE_NEXT_ROW_FLAGS:
    {
        TableNextRow((ImGuiTableRowFlags)inst->table_flags, inst->float_value);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TAB_ITEM_BUTTON:
    {
        if (TabItemButton(inst->menu_title.c_str(), (ImGuiTabItemFlags)inst->table_flags))
            module::core::graphics::ui::c_ui::fire_callback_void(inst->button_callback);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BUTTON_EX:
    {
        if (ButtonEx(inst->button_title.c_str(), ImVec2(inst->image_size[0], inst->image_size[1]),
                     (ImGuiButtonFlags)inst->table_flags))
            module::core::graphics::ui::c_ui::fire_callback_void(inst->button_callback);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::ARROW_BUTTON_EX:
    {
        ArrowButtonEx(inst->menu_title.c_str(), (ImGuiDir)inst->style_index,
                      ImVec2(inst->image_size[0], inst->image_size[1]), (ImGuiButtonFlags)inst->table_flags);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BEGIN_TOOLTIP_EX:
    {
        BeginTooltipEx((ImGuiTooltipFlags)inst->table_flags, (ImGuiWindowFlags)inst->style_index);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BEGIN_GROUP:
    {
        BeginGroup();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::END_GROUP:
    {
        EndGroup();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BEGIN_LIST_BOX:
    {
        g_listBoxOpenStack.push_back(
            BeginListBox(inst->menu_title.c_str(), ImVec2(inst->child_size[0], inst->child_size[1])));
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::END_LIST_BOX:
    {
        if (!g_listBoxOpenStack.empty())
        {
            if (g_listBoxOpenStack.back())
                EndListBox();
            g_listBoxOpenStack.pop_back();
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BEGIN_TOOLTIP:
    {
        BeginTooltip();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::END_TOOLTIP:
    {
        EndTooltip();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SET_ITEM_ALLOW_OVERLAP:
    {
        SetItemAllowOverlap();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SET_CURSOR_SCREEN_POS:
    {
        SetCursorScreenPos(ImVec2(inst->window_pos[0], inst->window_pos[1]));
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::OPEN_POPUP_ON_ITEM_CLICK:
    {
        OpenPopupOnItemClick(inst->menu_title.empty() ? nullptr : inst->menu_title.c_str(),
                             (ImGuiPopupFlags)inst->table_flags);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SET_TAB_ITEM_CLOSED:
    {
        SetTabItemClosed(inst->menu_title.c_str());
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BEGIN_DRAG_SOURCE:
    {
        const bool open = BeginDragDropSource(inst->table_flags);
        g_dragSourceStack.push_back(open);
        {
            std::lock_guard<std::mutex> lock(g_popupMutex);
            g_popupOpen[std::string("drag:") + window_name] = open;
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::END_DRAG_SOURCE:
    {
        if (!g_dragSourceStack.empty())
        {
            if (g_dragSourceStack.back())
                EndDragDropSource();
            g_dragSourceStack.pop_back();
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SET_DRAG_PAYLOAD:
    {
        if (!g_dragSourceStack.empty() && g_dragSourceStack.back())
            SetDragDropPayload(inst->menu_title.c_str(), inst->text_content.data(), inst->text_content.size());
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BEGIN_DRAG_TARGET:
    {
        const bool open = BeginDragDropTarget();
        g_dragTargetStack.push_back(open);
        {
            std::lock_guard<std::mutex> lock(g_popupMutex);
            g_popupOpen[std::string("target:") + window_name] = open;
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::END_DRAG_TARGET:
    {
        if (!g_dragTargetStack.empty())
        {
            if (g_dragTargetStack.back())
                EndDragDropTarget();
            g_dragTargetStack.pop_back();
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::ALIGN_TEXT:
    {
        AlignTextToFramePadding();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SLIDER_ANGLE:
    {
        std::string id = window_name + ("/angle/") + inst->slider_title;
        float& rad = slider_states[id];
        if (SliderAngle(inst->slider_title.c_str(), &rad, inst->slider_min, inst->slider_max))
            module::core::graphics::ui::c_ui::fire_callback_float(inst->slider_callback, rad);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::CALC_TEXT_SIZE:
    {
        const ImVec2 sz = CalcTextSize(inst->text_content.c_str());
        std::lock_guard<std::mutex> lock(g_popupMutex);
        g_textSizes[inst->text_content] = {sz.x, sz.y};
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::DRAW_CIRCLE:
    case module::core::graphics::ui::ui_instruction_t::DRAW_CIRCLE_FILLED:
    {
        ImDrawList* dl = GetWindowDrawList();
        const ImVec2 center(inst->window_pos[0], inst->window_pos[1]);
        const ImU32 col = GetColorU32(ImVec4(inst->color[0], inst->color[1], inst->color[2], inst->color[3]));
        if (inst->type == module::core::graphics::ui::ui_instruction_t::DRAW_CIRCLE)
            dl->AddCircle(center, inst->float_value, col, 0, 1.5f);
        else
            dl->AddCircleFilled(center, inst->float_value, col);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::DRAW_LINE:
    {
        ImDrawList* dl = GetWindowDrawList();
        const ImU32 col = GetColorU32(ImVec4(inst->color[0], inst->color[1], inst->color[2], inst->color[3]));
        dl->AddLine(ImVec2(inst->window_pos[0], inst->window_pos[1]), ImVec2(inst->image_size[0], inst->image_size[1]),
                    col, 1.5f);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::DRAW_RECT:
    case module::core::graphics::ui::ui_instruction_t::DRAW_RECT_FILLED:
    {
        ImDrawList* dl = GetWindowDrawList();
        const ImU32 col = GetColorU32(ImVec4(inst->color[0], inst->color[1], inst->color[2], inst->color[3]));
        const ImVec2 p1(inst->window_pos[0], inst->window_pos[1]);
        const ImVec2 p2(inst->image_size[0], inst->image_size[1]);
        if (inst->type == module::core::graphics::ui::ui_instruction_t::DRAW_RECT)
            dl->AddRect(p1, p2, col, 0.f, 0, 1.5f);
        else
            dl->AddRectFilled(p1, p2, col);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::DRAW_TEXT:
    {
        ImDrawList* dl = GetWindowDrawList();
        const ImU32 col = GetColorU32(ImVec4(inst->color[0], inst->color[1], inst->color[2], inst->color[3]));
        dl->AddText(ImVec2(inst->window_pos[0], inst->window_pos[1]), col, inst->text_content.c_str());
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::DOCK_SPACE:
    {
        DockSpace(GetID(inst->menu_title.c_str()), ImVec2(inst->window_size[0], inst->window_size[1]),
                  (ImGuiDockNodeFlags)inst->table_flags);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::ACCEPT_DRAG_PAYLOAD:
    {
        const ImGuiPayload* payload = AcceptDragDropPayload(inst->menu_title.c_str(), inst->table_flags);
        if (payload && payload->Data && payload->DataSize > 0)
        {
            std::lock_guard<std::mutex> lock(g_popupMutex);
            g_payloads[inst->menu_title] =
                std::string(static_cast<const char*>(payload->Data), (size_t)payload->DataSize);
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::GET_STYLE_COLOR:
    {
        if (inst->style_index >= 0 && inst->style_index < ImGuiCol_COUNT)
        {
            const ImVec4 col = GetStyleColorVec4((ImGuiCol)inst->style_index);
            std::lock_guard<std::mutex> lock(g_popupMutex);
            g_styleColors[inst->style_index][0] = col.x;
            g_styleColors[inst->style_index][1] = col.y;
            g_styleColors[inst->style_index][2] = col.z;
            g_styleColors[inst->style_index][3] = col.w;
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::INPUT_MULTILINE:
    {
        char buf[512];
        strncpy_s(buf, inst->input_text.c_str(), sizeof(buf) - 1);
        if (InputTextMultiline(inst->input_title.c_str(), buf, sizeof(buf), ImVec2(0, 0)))
        {
            inst->input_text = buf;
            module::core::graphics::ui::c_ui::fire_callback_str(inst->input_callback, inst->input_text);
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::INPUT_WITH_HINT:
    {
        char buf[512] = {};
        if (InputTextWithHint(inst->input_title.c_str(), inst->text_title.c_str(), buf, sizeof(buf)))
            module::core::graphics::ui::c_ui::fire_callback_str(inst->input_callback, buf);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::COLOR_BUTTON:
    {
        if (ColorButton(inst->text_title.c_str(),
                        ImVec4(inst->color[0], inst->color[1], inst->color[2], inst->color[3])))
            module::core::graphics::ui::c_ui::fire_callback_void(inst->button_callback);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SEPARATOR_TEXT:
    {
        // This ImGui version has no SeparatorText: draw the text and a
        // separator instead of silently dropping the instruction.
        TextUnformatted(inst->text_title.c_str());
        Separator();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::INDENT:
    {
        Indent();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::UNINDENT:
    {
        Unindent();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SET_NEXT_ITEM_OPEN:
    {
        SetNextItemOpen(inst->window_flag);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SET_SCROLL_HERE_Y:
    {
        SetScrollHereY(inst->float_value);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SET_ITEM_DEFAULT_FOCUS:
    {
        SetItemDefaultFocus();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::STYLE_COLORS:
    {
        switch (inst->style_index)
        {
        case 0:
            StyleColorsDark();
            break;
        case 1:
            StyleColorsClassic();
            break;
        case 2:
            StyleColorsLight();
            break;
        default:
            break;
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::RADIO:
    {
        if (RadioButton(inst->radio_title.c_str(), inst->radio_selected))
            module::core::graphics::ui::c_ui::fire_callback_void(inst->radio_callback);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::PLOT_LINES:
    {
        if (!inst->plot_values.empty())
            PlotLines(inst->plot_title.c_str(), inst->plot_values.data(), (int)inst->plot_values.size(), 0, nullptr,
                      inst->plot_min, inst->plot_max);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::PLOT_HISTOGRAM:
    {
        if (!inst->plot_values.empty())
            PlotHistogram(inst->plot_title.c_str(), inst->plot_values.data(), (int)inst->plot_values.size(), 0, nullptr,
                          inst->plot_min, inst->plot_max);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::PUSH_FONT:
    {
        ImFont* f = inst->font_ptr ? static_cast<ImFont*>(inst->font_ptr) : nullptr;
        ImFontAtlas* fonts = GetIO().Fonts;
        if (!f && fonts && !inst->font_name.empty())
        {
            for (int i = 0; i < fonts->Fonts.Size; ++i)
            {
                ImFont* candidate = fonts->Fonts[i];
                if (candidate && candidate->ConfigData && candidate->ConfigData->Name[0] &&
                    inst->font_name == candidate->ConfigData->Name)
                {
                    f = candidate;
                    break;
                }
            }
        }
        if (!f && fonts && inst->font_index >= 0 && inst->font_index < fonts->Fonts.Size)
            f = fonts->Fonts[inst->font_index];
        if (f)
            PushFont(f);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::POP_FONT:
    {
        PopFont();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::PUSH_STYLE_COLOR:
    {
        PushStyleColor(inst->style_index,
                       ImVec4(inst->style_color[0], inst->style_color[1], inst->style_color[2], inst->style_color[3]));
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::POP_STYLE_COLOR:
    {
        PopStyleColor(inst->pop_count);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BEGIN_CHILD:
    {
        BeginChild(inst->child_id.c_str(), ImVec2(inst->child_size[0], inst->child_size[1]), inst->child_border,
                   (ImGuiWindowFlags)inst->child_flags);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::END_CHILD:
    {
        EndChild();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::PUSH_ITEM_WIDTH:
    {
        PushItemWidth(inst->item_width);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::POP_ITEM_WIDTH:
    {
        PopItemWidth();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SET_NEXT_ITEM_WIDTH:
    {
        SetNextItemWidth(inst->item_width);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BEGIN_MENU_BAR:
    {
        g_menuBarOpen = BeginMenuBar();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::END_MENU_BAR:
    {
        if (g_menuBarOpen)
            EndMenuBar();
        g_menuBarOpen = false;
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BEGIN_MENU:
    {
        g_menuOpen.push_back(ImGui::BeginMenu(inst->menu_title.c_str()));
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::END_MENU:
    {
        // Qualified: user32 also exports EndMenu, which makes an unqualified
        // call ambiguous under `using namespace ImGui`.
        if (!g_menuOpen.empty())
        {
            if (g_menuOpen.back())
                ImGui::EndMenu();
            g_menuOpen.pop_back();
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::MENU_ITEM:
    {
        if (MenuItem(inst->menu_title.c_str()))
            module::core::graphics::ui::c_ui::fire_callback_void(inst->button_callback);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BEGIN_TABLE:
    {
        const bool open = BeginTable(inst->table_id.c_str(), inst->table_columns, (ImGuiTableFlags)inst->table_flags);
        g_tableOpen.push_back(open);
        if (open)
        {
            std::lock_guard<std::mutex> lock(g_tableStateMutex);
            TableState& st = g_tableState[window_name];
            st.columnCount = inst->table_columns;
            st.currentColumn = -1;
            st.rowIndex = -1;
            st.columnNames.clear();
            st.columnFlagsList.clear();
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::END_TABLE:
    {
        if (!g_tableOpen.empty())
        {
            if (g_tableOpen.back())
                EndTable();
            g_tableOpen.pop_back();
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TABLE_NEXT_ROW:
    {
        TableNextRow();
        std::lock_guard<std::mutex> lock(g_tableStateMutex);
        TableState& st = g_tableState[window_name];
        ++st.rowIndex;
        st.currentColumn = -1;
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TABLE_NEXT_COLUMN:
    {
        TableNextColumn();
        std::lock_guard<std::mutex> lock(g_tableStateMutex);
        TableState& st = g_tableState[window_name];
        ++st.currentColumn;
        st.columnFlags = (int)TableGetColumnFlags();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TABLE_SET_COLUMN_INDEX:
    {
        TableSetColumnIndex((int)inst->style_index);
        std::lock_guard<std::mutex> lock(g_tableStateMutex);
        TableState& st = g_tableState[window_name];
        st.currentColumn = (int)inst->style_index;
        st.columnFlags = (int)TableGetColumnFlags();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TABLE_SETUP_SCROLL_FREEZE:
    {
        TableSetupScrollFreeze(inst->columns_count, inst->table_columns);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::PUSH_CLIP_RECT:
    {
        PushClipRect(ImVec2(inst->window_pos[0], inst->window_pos[1]),
                     ImVec2(inst->window_size[0], inst->window_size[1]), inst->window_flag);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::POP_CLIP_RECT:
    {
        PopClipRect();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SET_SCROLL_HERE_X:
    {
        SetScrollHereX(inst->float_value);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::PUSH_ALLOW_KEYBOARD_FOCUS:
    {
        PushAllowKeyboardFocus(inst->window_flag);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::POP_ALLOW_KEYBOARD_FOCUS:
    {
        PopAllowKeyboardFocus();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TABLE_SETUP_COLUMN:
    {
        TableSetupColumn(inst->column_name.c_str(), (ImGuiTableColumnFlags)inst->table_flags, inst->float_value);
        std::lock_guard<std::mutex> lock(g_tableStateMutex);
        TableState& st = g_tableState[window_name];
        st.columnNames.push_back(inst->column_name);
        st.columnFlagsList.push_back((int)TableGetColumnFlags((int)st.columnNames.size()));
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TABLE_HEADERS_ROW:
    {
        TableHeadersRow();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::OPEN_POPUP:
    {
        OpenPopup(inst->menu_title.c_str());
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BEGIN_POPUP:
    {
        const bool open = BeginPopup(inst->menu_title.c_str());
        g_popupOpenStack.push_back(open);
        {
            std::lock_guard<std::mutex> lock(g_popupMutex);
            g_popupOpen[inst->menu_title] = open;
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::END_POPUP:
    {
        if (!g_popupOpenStack.empty())
        {
            if (g_popupOpenStack.back())
                EndPopup();
            g_popupOpenStack.pop_back();
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::CLOSE_CURRENT_POPUP:
    {
        CloseCurrentPopup();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::PUSH_TEXT_WRAP:
    {
        PushTextWrapPos(inst->float_value);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::POP_TEXT_WRAP:
    {
        PopTextWrapPos();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::KEYBOARD_FOCUS:
    {
        SetKeyboardFocusHere();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::DRAG_FLOAT:
    {
        std::string id = window_name + ("/drag/") + inst->slider_title;
        float& v = slider_states[id];
        if (DragFloat(inst->slider_title.c_str(), &v, 0.1f, inst->slider_min, inst->slider_max))
            module::core::graphics::ui::c_ui::fire_callback_float(inst->slider_callback, v);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::DRAG_INT:
    {
        std::string id = window_name + ("/dragi/") + inst->slider_title;
        int& v = combo_states[id];
        if (DragInt(inst->slider_title.c_str(), &v, 1, (int)inst->slider_min, (int)inst->slider_max))
            module::core::graphics::ui::c_ui::fire_callback_int(inst->slider_callback, v);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::INPUT_FLOAT:
    {
        std::string id = window_name + ("/inf/") + inst->input_title;
        float& v = slider_states[id];
        if (InputFloat(inst->input_title.c_str(), &v))
            module::core::graphics::ui::c_ui::fire_callback_float(inst->input_callback, v);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::INPUT_INT:
    {
        std::string id = window_name + ("/ini/") + inst->input_title;
        int& v = combo_states[id];
        if (InputInt(inst->input_title.c_str(), &v))
            module::core::graphics::ui::c_ui::fire_callback_int(inst->input_callback, v);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::GET_ID:
    {
        const uint32_t id = GetID(inst->menu_title.c_str());
        std::lock_guard<std::mutex> lock(g_popupMutex);
        g_ids[inst->menu_title] = id;
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::TEXT_EX:
    {
        TextUnformatted(inst->text_title.c_str());
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BEGIN_POPUP_CONTEXT:
    {
        const char* id = inst->menu_title.empty() ? nullptr : inst->menu_title.c_str();
        bool open = false;
        if (inst->style_index == 1)
            open = BeginPopupContextWindow(id, (ImGuiPopupFlags)inst->table_flags);
        else if (inst->style_index == 2)
            open = BeginPopupContextVoid(id, (ImGuiPopupFlags)inst->table_flags);
        else
            open = BeginPopupContextItem(id, (ImGuiPopupFlags)inst->table_flags);
        g_popupOpenStack.push_back(open);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BEGIN_COMBO:
    {
        const bool open = BeginCombo(inst->menu_title.c_str(), inst->text_title.c_str());
        g_comboOpenStack.push_back(open);
        {
            std::lock_guard<std::mutex> lock(g_popupMutex);
            g_popupOpen[("combo:") + inst->menu_title] = open;
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::END_COMBO:
    {
        if (!g_comboOpenStack.empty())
        {
            if (g_comboOpenStack.back())
                EndCombo();
            g_comboOpenStack.pop_back();
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::PUSH_ITEM_FLAG:
    {
        PushItemFlag((ImGuiItemFlags)inst->style_index, inst->window_flag);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::POP_ITEM_FLAG:
    {
        PopItemFlag();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::SET_MOUSE_CURSOR:
    {
        SetMouseCursor((ImGuiMouseCursor)inst->style_index);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BEGIN_POPUP_MODAL:
    {
        bool open = inst->window_flag;
        const bool shown = BeginPopupModal(inst->menu_title.c_str(), &open);
        g_popupOpenStack.push_back(shown);
        {
            std::lock_guard<std::mutex> lock(g_popupMutex);
            g_popupOpen[inst->menu_title] = shown;
        }
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::BEGIN_MAIN_MENU_BAR:
    {
        g_mainMenuBarOpen = BeginMainMenuBar();
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::END_MAIN_MENU_BAR:
    {
        if (g_mainMenuBarOpen)
            EndMainMenuBar();
        g_mainMenuBarOpen = false;
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::PUSH_STYLE_VAR:
    {
        if (inst->style_var_is_vec)
            PushStyleVar((ImGuiStyleVar)inst->style_var_index, ImVec2(inst->style_var_vec[0], inst->style_var_vec[1]));
        else
            PushStyleVar((ImGuiStyleVar)inst->style_var_index, inst->style_var_value);
        break;
    }
    case module::core::graphics::ui::ui_instruction_t::POP_STYLE_VAR:
    {
        PopStyleVar(inst->pop_count);
        break;
    }
    default:
        break;
    }

    // Per-item hover state for ImGui.IsItemHovered: only item-producing
    // instructions get an entry, and entries are ordinal-matched with the
    // Lua build order (one-frame stale by design).
    bool isItem = false;
    switch (inst->type)
    {
    case module::core::graphics::ui::ui_instruction_t::BUTTON:
    case module::core::graphics::ui::ui_instruction_t::CHECKBOX:
    case module::core::graphics::ui::ui_instruction_t::INPUT:
    case module::core::graphics::ui::ui_instruction_t::SLIDER:
    case module::core::graphics::ui::ui_instruction_t::LISTBOX:
    case module::core::graphics::ui::ui_instruction_t::COMBO:
    case module::core::graphics::ui::ui_instruction_t::COLOR_PICKER:
    case module::core::graphics::ui::ui_instruction_t::SELECTABLE:
    case module::core::graphics::ui::ui_instruction_t::RADIO:
    case module::core::graphics::ui::ui_instruction_t::MENU_ITEM:
    case module::core::graphics::ui::ui_instruction_t::TABITEM:
    case module::core::graphics::ui::ui_instruction_t::DRAG_FLOAT:
    case module::core::graphics::ui::ui_instruction_t::DRAG_INT:
    case module::core::graphics::ui::ui_instruction_t::INPUT_FLOAT:
    case module::core::graphics::ui::ui_instruction_t::INPUT_INT:
    case module::core::graphics::ui::ui_instruction_t::IMAGE_BUTTON:
    case module::core::graphics::ui::ui_instruction_t::TAB_ITEM_BUTTON:
    case module::core::graphics::ui::ui_instruction_t::SMALL_BUTTON:
    case module::core::graphics::ui::ui_instruction_t::ARROW_BUTTON:
    case module::core::graphics::ui::ui_instruction_t::INVISIBLE_BUTTON:
        isItem = true;
        break;
    default:
        break;
    }
    if (isItem)
    {
        ItemState st;
        const ImVec2 mn = GetItemRectMin();
        const ImVec2 mx = GetItemRectMax();
        st.minX = mn.x;
        st.minY = mn.y;
        st.maxX = mx.x;
        st.maxY = mx.y;
        st.hover = IsItemHovered() ? 1 : 0;
        st.active = IsItemActive() ? 1 : 0;
        st.clicked = IsItemClicked() ? 1 : 0;
        st.edited = IsItemEdited() ? 1 : 0;
        st.focused = IsItemFocused() ? 1 : 0;
        st.visible = IsItemVisible() ? 1 : 0;
        st.activated = IsItemActivated() ? 1 : 0;
        st.deactivated = IsItemDeactivated() ? 1 : 0;
        st.deactivatedAfterEdit = IsItemDeactivatedAfterEdit() ? 1 : 0;
        st.toggledOpen = IsItemToggledOpen() ? 1 : 0;
        std::lock_guard<std::mutex> lock(g_itemMutex);
        g_items[window_name].push_back(st);
    }
}

void module::core::graphics::ui::c_ui::draw_lua_ui()
{
    using namespace ImGui;
    std::lock_guard<std::mutex> queueLock(module::core::graphics::ui::ui_queue_mutex);
    std::unordered_map<std::string, std::vector<module::core::graphics::ui::ui_instruction_t*>> window_map;
    for (auto& inst : ui_queue)
        window_map[inst.ui_title].push_back(&inst);
    for (auto& [window_name, instructions] : window_map)
    {
        g_menuOpen.clear();
        g_tableOpen.clear();
        g_popupOpenStack.clear();
        g_listBoxOpenStack.clear();
        g_comboOpenStack.clear();
        g_dragSourceStack.clear();
        g_dragTargetStack.clear();
        g_menuBarOpen = false;
        g_mainMenuBarOpen = false;
        {
            std::lock_guard<std::mutex> itemLock(g_itemMutex);
            g_items[window_name].clear();
            WindowState ws;
            ws.focused = IsWindowFocused();
            ws.hovered = IsWindowHovered();
            ws.appearing = IsWindowAppearing();
            ws.collapsed = IsWindowCollapsed();
            g_windowState[window_name] = ws;
        }
        g_fontSize.store(GetFontSize(), std::memory_order_relaxed);
        g_textLineHeight.store(GetTextLineHeight(), std::memory_order_relaxed);
        {
            const ImVec2 wp = GetWindowPos();
            const ImVec2 ws = GetWindowSize();
            g_winPosX.store(wp.x, std::memory_order_relaxed);
            g_winPosY.store(wp.y, std::memory_order_relaxed);
            g_winW.store(ws.x, std::memory_order_relaxed);
            g_winH.store(ws.y, std::memory_order_relaxed);
        }
        // Window-level settings must be applied before Begin.
        for (auto* pre : instructions)
        {
            if (pre->type == module::core::graphics::ui::ui_instruction_t::SET_WINDOW_SIZE)
                SetNextWindowSize(ImVec2(pre->window_size[0], pre->window_size[1]), (ImGuiCond)pre->window_cond);
            else if (pre->type == module::core::graphics::ui::ui_instruction_t::SET_WINDOW_POS)
                SetNextWindowPos(ImVec2(pre->window_pos[0], pre->window_pos[1]), (ImGuiCond)pre->window_cond,
                                 ImVec2(pre->window_pivot[0], pre->window_pivot[1]));
            else if (pre->type == module::core::graphics::ui::ui_instruction_t::SET_WINDOW_COLLAPSED)
                SetNextWindowCollapsed(pre->window_flag);
            else if (pre->type == module::core::graphics::ui::ui_instruction_t::SET_WINDOW_FOCUS)
                SetNextWindowFocus();
            else if (pre->type == module::core::graphics::ui::ui_instruction_t::SET_WINDOW_BG_ALPHA)
                SetNextWindowBgAlpha(pre->float_value);
            else if (pre->type == module::core::graphics::ui::ui_instruction_t::SET_WINDOW_CONTENT_SIZE)
                SetNextWindowContentSize(ImVec2(pre->window_size[0], pre->window_size[1]));
            else if (pre->type == module::core::graphics::ui::ui_instruction_t::SET_NEXT_WINDOW_SCROLL)
                SetNextWindowScroll(ImVec2(pre->window_pos[0], pre->window_pos[1]));
            else if (pre->type == module::core::graphics::ui::ui_instruction_t::SET_WINDOW_SIZE_CONSTRAINTS)
                SetNextWindowSizeConstraints(ImVec2(pre->window_pos[0], pre->window_pos[1]),
                                             ImVec2(pre->window_size[0], pre->window_size[1]), nullptr, nullptr);
        }
        if (!Begin(window_name.c_str()))
        {
            End();
            continue;
        }
        snapshot_lua_window_state();
        // Sequential replay: tab bars open in place, and only the selected
        // tab's content renders. A closed popup's contents are skipped until
        // their matching EndPopup.
        using Type = module::core::graphics::ui::ui_instruction_t::Type;
        int popupSkip = 0;
        bool tabBarOpen = false;
        bool tabOpen = false;
        bool tabSelected = false;
        for (auto* inst : instructions)
        {
            if (inst->type == Type::TABBAR)
            {
                if (tabOpen)
                {
                    EndTabItem();
                    tabOpen = false;
                }
                if (tabBarOpen)
                    EndTabBar();
                tabBarOpen = BeginTabBar(inst->tabbar_title.c_str());
                tabSelected = false;
                continue;
            }
            if (inst->type == Type::TABITEM)
            {
                if (!tabBarOpen)
                    continue;
                if (tabOpen)
                {
                    EndTabItem();
                    tabOpen = false;
                }
                tabOpen = BeginTabItem(inst->tabitem_title.c_str()) != 0;
                tabSelected = tabOpen;
                continue;
            }
            if (tabBarOpen && !tabSelected)
                continue; // content of a tab that is not selected

            const bool isPopupBegin = inst->type == Type::BEGIN_POPUP || inst->type == Type::BEGIN_POPUP_MODAL ||
                                      inst->type == Type::BEGIN_POPUP_CONTEXT;
            const bool isBlockBegin = isPopupBegin || inst->type == Type::BEGIN_COMBO;
            const bool isBlockEnd = inst->type == Type::END_POPUP || inst->type == Type::END_COMBO;
            if (popupSkip > 0)
            {
                if (isBlockBegin)
                    ++popupSkip;
                else if (isBlockEnd)
                {
                    --popupSkip;
                    if (popupSkip == 0)
                        render_instruction(inst, window_name);
                }
                continue;
            }
            render_instruction(inst, window_name);
            if (isPopupBegin && !g_popupOpenStack.empty() && !g_popupOpenStack.back())
                popupSkip = 1;
            else if (inst->type == Type::BEGIN_COMBO && !g_comboOpenStack.empty() && !g_comboOpenStack.back())
                popupSkip = 1;
        }
        if (tabOpen)
            EndTabItem();
        if (tabBarOpen)
            EndTabBar();
        g_scrollX.store(GetScrollX(), std::memory_order_relaxed);
        g_scrollY.store(GetScrollY(), std::memory_order_relaxed);
        {
            const ImVec2 cm = GetContentRegionMax();
            const ImVec2 cs = GetCursorStartPos();
            g_contentMaxX.store(cm.x, std::memory_order_relaxed);
            g_contentMaxY.store(cm.y, std::memory_order_relaxed);
            g_cursorStartX.store(cs.x, std::memory_order_relaxed);
            g_cursorStartY.store(cs.y, std::memory_order_relaxed);
            g_scrollMaxX.store(GetScrollMaxX(), std::memory_order_relaxed);
            g_scrollMaxY.store(GetScrollMaxY(), std::memory_order_relaxed);
        }
        End();
    }

    g_frameH.store(GetFrameHeight(), std::memory_order_relaxed);
    g_frameHS.store(GetFrameHeightWithSpacing(), std::memory_order_relaxed);
    g_textLineSpacing.store(GetTextLineHeightWithSpacing(), std::memory_order_relaxed);
    g_anyItem[0].store(IsAnyItemHovered() ? 1 : 0, std::memory_order_relaxed);
    g_anyItem[1].store(IsAnyItemActive() ? 1 : 0, std::memory_order_relaxed);
    g_anyItem[2].store(IsAnyItemFocused() ? 1 : 0, std::memory_order_relaxed);
    g_mouseCursor.store((int)GetMouseCursor(), std::memory_order_relaxed);
}

namespace
{
constexpr ImU32 kBgBlack = IM_COL32(0, 0, 0, 255);
constexpr ImU32 kBgSurface = IM_COL32(8, 8, 10, 255);
constexpr ImU32 kBgActive = IM_COL32(20, 20, 23, 255);
constexpr ImU32 kBgHover = IM_COL32(27, 27, 31, 255);
constexpr ImU32 kBgPrimary = IM_COL32(18, 18, 22, 255);
constexpr ImU32 kBgPrimaryHover = IM_COL32(28, 28, 34, 255);
constexpr ImU32 kBorder = IM_COL32(30, 30, 34, 255);
constexpr ImU32 kBorderStrong = IM_COL32(45, 45, 51, 255);
constexpr ImU32 kTextPrimary = IM_COL32(242, 244, 248, 255);
constexpr ImU32 kTextSecondary = IM_COL32(160, 166, 176, 255);
constexpr ImU32 kTextMuted = IM_COL32(90, 96, 107, 255);
constexpr ImU32 kBlue = IM_COL32(88, 166, 255, 255);
constexpr ImU32 kGreen = IM_COL32(63, 185, 80, 255);
constexpr ImU32 kRed = IM_COL32(248, 81, 73, 255);

struct pending_file_open_t
{
    std::string name;
    std::string content;
};

std::mutex& file_open_mutex()
{
    static std::mutex m;
    return m;
}

std::deque<pending_file_open_t>& file_open_queue()
{
    static std::deque<pending_file_open_t> q;
    return q;
}

void launch_open_file_dialog()
{
    std::thread(
        []()
        {
            wchar_t path[MAX_PATH] = {};
            OPENFILENAMEW ofn{};
            ofn.lStructSize = sizeof(ofn);
            ofn.lpstrFilter = L"Lua Scripts (*.lua;*.luau;*.txt)\0*.lua;*.luau;*.txt\0All Files (*.*)\0*.*\0";
            ofn.lpstrFile = path;
            ofn.nMaxFile = MAX_PATH;
            ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
            if (!GetOpenFileNameW(&ofn))
                return;

            std::ifstream in(path, std::ios::binary);
            if (!in)
                return;
            std::ostringstream ss;
            ss << in.rdbuf();
            std::filesystem::path p(path);
            std::lock_guard<std::mutex> lk(file_open_mutex());
            file_open_queue().push_back({p.filename().string(), ss.str()});
        })
        .detach();
}

void launch_save_file_dialog(std::string default_name, std::string content)
{
    std::thread(
        [name = std::move(default_name), data = std::move(content)]()
        {
            wchar_t path[MAX_PATH] = {};
            std::wstring wname(name.begin(), name.end());
            wcsncpy_s(path, wname.c_str(), _TRUNCATE);

            OPENFILENAMEW ofn{};
            ofn.lStructSize = sizeof(ofn);
            ofn.lpstrFilter = L"Lua Scripts (*.lua)\0*.lua\0All Files (*.*)\0*.*\0";
            ofn.lpstrDefExt = L"lua";
            ofn.lpstrFile = path;
            ofn.nMaxFile = MAX_PATH;
            ofn.Flags = OFN_OVERWRITEPROMPT | OFN_NOCHANGEDIR;
            if (!GetSaveFileNameW(&ofn))
                return;

            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            if (out)
                out.write(data.data(), static_cast<std::streamsize>(data.size()));
        })
        .detach();
}

bool contains_icase(const std::string& haystack, const char* needle)
{
    if (!needle || needle[0] == '\0')
        return true;
    const size_t nlen = std::strlen(needle);
    if (nlen > haystack.size())
        return false;
    for (size_t i = 0; i + nlen <= haystack.size(); ++i)
    {
        bool match = true;
        for (size_t j = 0; j < nlen; ++j)
        {
            if (std::tolower(static_cast<unsigned char>(haystack[i + j])) !=
                std::tolower(static_cast<unsigned char>(needle[j])))
            {
                match = false;
                break;
            }
        }
        if (match)
            return true;
    }
    return false;
}

void draw_lua_logo(ImDrawList* dl, ImVec2 center, float radius, ImU32 color)
{
    dl->AddCircleFilled(ImVec2(center.x - radius * 0.08f, center.y + radius * 0.08f), radius * 0.78f, color, 20);
    dl->AddCircleFilled(ImVec2(center.x + radius * 0.25f, center.y - radius * 0.24f), radius * 0.23f, kBgBlack, 12);
    dl->AddCircleFilled(ImVec2(center.x + radius * 0.76f, center.y - radius * 0.74f), radius * 0.21f, color, 12);
}

void draw_atlas_icon(int icon, ImVec2 center, float size, ImU32 tint)
{
    void* atlas = module::core::graphics::ui::c_ui::icon_atlas;
    if (!atlas)
        return;

    const float atlas_w = static_cast<float>(module::core::graphics::ui::icon_atlas_width);
    const float u0 = (icon * module::core::graphics::ui::icon_atlas_cell) / atlas_w;
    const float u1 = ((icon + 1) * module::core::graphics::ui::icon_atlas_cell) / atlas_w;
    const float h = size * 0.5f;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImTextureID tex = reinterpret_cast<ImTextureID>(atlas);
    dl->AddImage(tex, ImVec2(center.x - h, center.y - h), ImVec2(center.x + h, center.y + h), ImVec2(u0, 0.0f),
                 ImVec2(u1, 1.0f), tint);
    dl->AddImage(tex, ImVec2(center.x - h + 0.65f, center.y - h), ImVec2(center.x + h + 0.65f, center.y + h),
                 ImVec2(u0, 0.0f), ImVec2(u1, 1.0f), tint);
    dl->AddImage(tex, ImVec2(center.x - h, center.y - h + 0.65f), ImVec2(center.x + h, center.y + h + 0.65f),
                 ImVec2(u0, 0.0f), ImVec2(u1, 1.0f), tint);
}

bool atlas_square_btn(const char* id, int icon, float size, bool active, const char* tooltip)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(size, size));
    const bool hovered = ImGui::IsItemHovered();

    if (active)
        dl->AddRectFilled(p, ImVec2(p.x + size, p.y + size), kBgActive, 4.0f);
    else if (hovered)
        dl->AddRectFilled(p, ImVec2(p.x + size, p.y + size), kBgHover, 4.0f);

    if (active)
        dl->AddRect(p, ImVec2(p.x + size, p.y + size), kBorderStrong, 4.0f);

    const ImU32 tint = (active || hovered) ? IM_COL32(250, 252, 255, 255) : IM_COL32(185, 192, 204, 255);
    draw_atlas_icon(icon, ImVec2(p.x + size * 0.5f, p.y + size * 0.5f), size * 0.72f, tint);

    if (hovered && tooltip && tooltip[0] != '\0')
        ImGui::SetTooltip("%s", tooltip);
    return clicked;
}

enum class vec_icon
{
    terminal,
    pulse,
    settings,
    minimize,
    close,
    play,
    trash,
    clipboard,
    folder,
    save,
    plug,
    search,
    browse,
    refresh
};

void draw_vec_icon(ImDrawList* dl, vec_icon icon, ImVec2 c, float s, ImU32 col)
{
    const float h = s * 0.5f;
    switch (icon)
    {
    case vec_icon::terminal:
        dl->AddRect(ImVec2(c.x - h, c.y - h * 0.85f), ImVec2(c.x + h, c.y + h * 0.85f), col, 2.0f, 0, 1.3f);
        dl->AddLine(ImVec2(c.x - h * 0.55f, c.y - h * 0.25f), ImVec2(c.x - h * 0.15f, c.y + h * 0.05f), col, 1.4f);
        dl->AddLine(ImVec2(c.x - h * 0.15f, c.y + h * 0.05f), ImVec2(c.x - h * 0.55f, c.y + h * 0.35f), col, 1.4f);
        dl->AddLine(ImVec2(c.x + h * 0.05f, c.y + h * 0.35f), ImVec2(c.x + h * 0.55f, c.y + h * 0.35f), col, 1.4f);
        break;
    case vec_icon::pulse:
    {
        ImVec2 pts[6] = {
            ImVec2(c.x - h, c.y),
            ImVec2(c.x - h * 0.45f, c.y),
            ImVec2(c.x - h * 0.18f, c.y - h * 0.65f),
            ImVec2(c.x + h * 0.18f, c.y + h * 0.65f),
            ImVec2(c.x + h * 0.45f, c.y),
            ImVec2(c.x + h, c.y),
        };
        dl->AddPolyline(pts, 6, col, 0, 1.4f);
        break;
    }
    case vec_icon::settings:
        dl->AddCircle(c, h * 0.38f, col, 14, 1.4f);
        for (int i = 0; i < 8; ++i)
        {
            const float a = static_cast<float>(i) * 0.78539816f;
            dl->AddLine(ImVec2(c.x + std::cos(a) * h * 0.62f, c.y + std::sin(a) * h * 0.62f),
                        ImVec2(c.x + std::cos(a) * h * 0.92f, c.y + std::sin(a) * h * 0.92f), col, 1.4f);
        }
        break;
    case vec_icon::minimize:
        dl->AddLine(ImVec2(c.x - h * 0.72f, c.y), ImVec2(c.x + h * 0.72f, c.y), col, 1.9f);
        break;
    case vec_icon::close:
        dl->AddLine(ImVec2(c.x - h * 0.55f, c.y - h * 0.55f), ImVec2(c.x + h * 0.55f, c.y + h * 0.55f), col, 1.8f);
        dl->AddLine(ImVec2(c.x + h * 0.55f, c.y - h * 0.55f), ImVec2(c.x - h * 0.55f, c.y + h * 0.55f), col, 1.8f);
        break;
    case vec_icon::play:
        dl->AddTriangleFilled(ImVec2(c.x - h * 0.45f, c.y - h * 0.68f), ImVec2(c.x + h * 0.72f, c.y),
                              ImVec2(c.x - h * 0.45f, c.y + h * 0.68f), col);
        break;
    case vec_icon::trash:
        dl->AddLine(ImVec2(c.x - h * 0.75f, c.y - h * 0.45f), ImVec2(c.x + h * 0.75f, c.y - h * 0.45f), col, 1.85f);
        dl->AddRect(ImVec2(c.x - h * 0.28f, c.y - h * 0.80f), ImVec2(c.x + h * 0.28f, c.y - h * 0.45f), col, 1.0f, 0,
                    1.75f);
        dl->AddRect(ImVec2(c.x - h * 0.55f, c.y - h * 0.45f), ImVec2(c.x + h * 0.55f, c.y + h * 0.75f), col, 1.5f, 0,
                    1.75f);
        break;
    case vec_icon::clipboard:
        dl->AddRect(ImVec2(c.x - h * 0.35f, c.y - h * 0.85f), ImVec2(c.x + h * 0.35f, c.y - h * 0.48f), col, 1.0f, 0,
                    1.75f);
        dl->AddRect(ImVec2(c.x - h * 0.62f, c.y - h * 0.62f), ImVec2(c.x + h * 0.62f, c.y + h * 0.80f), col, 1.8f, 0,
                    1.75f);
        break;
    case vec_icon::folder:
    {
        ImVec2 pts[6] = {
            ImVec2(c.x - h * 0.80f, c.y - h * 0.55f),
            ImVec2(c.x - h * 0.20f, c.y - h * 0.55f),
            ImVec2(c.x, c.y - h * 0.30f),
            ImVec2(c.x + h * 0.80f, c.y - h * 0.30f),
            ImVec2(c.x + h * 0.80f, c.y + h * 0.62f),
            ImVec2(c.x - h * 0.80f, c.y + h * 0.62f),
        };
        dl->AddPolyline(pts, 6, col, ImDrawFlags_Closed, 1.8f);
        break;
    }
    case vec_icon::save:
        dl->AddRect(ImVec2(c.x - h * 0.72f, c.y - h * 0.72f), ImVec2(c.x + h * 0.72f, c.y + h * 0.72f), col, 1.5f, 0,
                    1.8f);
        dl->AddRect(ImVec2(c.x - h * 0.36f, c.y - h * 0.72f), ImVec2(c.x + h * 0.30f, c.y - h * 0.20f), col, 0.0f, 0,
                    1.6f);
        dl->AddRect(ImVec2(c.x - h * 0.42f, c.y + h * 0.14f), ImVec2(c.x + h * 0.42f, c.y + h * 0.72f), col, 0.0f, 0,
                    1.6f);
        break;
    case vec_icon::plug:
        dl->AddCircleFilled(c, h * 0.45f, col, 16);
        dl->AddCircle(c, h * 0.78f, IM_COL32(63, 185, 80, 90), 16, 1.5f);
        break;
    case vec_icon::search:
        dl->AddCircle(ImVec2(c.x - h * 0.18f, c.y - h * 0.18f), h * 0.52f, col, 16, 1.8f);
        dl->AddLine(ImVec2(c.x + h * 0.22f, c.y + h * 0.22f), ImVec2(c.x + h * 0.75f, c.y + h * 0.75f), col, 1.9f);
        break;
    case vec_icon::browse:
    {
        dl->AddCircle(c, h * 0.84f, col, 24, 1.4f);
        dl->AddLine(ImVec2(c.x - h * 0.84f, c.y), ImVec2(c.x + h * 0.84f, c.y), col, 1.3f);
        ImVec2 pts[25];
        for (int i = 0; i <= 24; ++i)
        {
            const float a = static_cast<float>(i) * 6.2831853f / 24.0f;
            pts[i] = ImVec2(c.x + std::cos(a) * h * 0.36f, c.y + std::sin(a) * h * 0.84f);
        }
        dl->AddPolyline(pts, 25, col, 0, 1.3f);
        break;
    }
    case vec_icon::refresh:
    {
        const float r = h * 0.66f;
        dl->PathArcTo(c, r, 0.7f, 5.5f, 24);
        dl->PathStroke(col, 0, 1.5f);
        const float a = 5.5f;
        const ImVec2 tip(c.x + std::cos(a) * r, c.y + std::sin(a) * r);
        const ImVec2 t1(tip.x - std::cos(a - 0.5f) * h * 0.36f, tip.y - std::sin(a - 0.5f) * h * 0.36f);
        const ImVec2 t2(tip.x - std::cos(a + 0.5f) * h * 0.36f, tip.y - std::sin(a + 0.5f) * h * 0.36f);
        dl->AddTriangleFilled(tip, t1, t2, col);
        break;
    }
    }
}

bool icon_square_btn(const char* id, vec_icon icon, float size, bool active, const char* tooltip, bool outlined = true,
                     ImU32 forced_tint = 0)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(size, size));
    const bool hovered = ImGui::IsItemHovered();

    if (active)
        dl->AddRectFilled(p, ImVec2(p.x + size, p.y + size), kBgActive, 4.0f);
    else if (hovered)
        dl->AddRectFilled(p, ImVec2(p.x + size, p.y + size), kBgHover, 4.0f);
    else if (outlined)
        dl->AddRectFilled(p, ImVec2(p.x + size, p.y + size), kBgSurface, 4.0f);

    if (active || outlined)
        dl->AddRect(p, ImVec2(p.x + size, p.y + size), (active || hovered) ? kBorderStrong : kBorder, 4.0f);

    ImU32 tint = forced_tint ? forced_tint : ((active || hovered) ? kTextPrimary : kTextSecondary);
    draw_vec_icon(dl, icon, ImVec2(p.x + size * 0.5f, p.y + size * 0.5f), size * 0.48f, tint);

    if (hovered && tooltip && tooltip[0] != '\0')
        ImGui::SetTooltip("%s", tooltip);
    return clicked;
}

bool execute_primary_btn(const char* id, float height, float scale)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const char* label = "Execute";
    const ImVec2 text_sz = ImGui::CalcTextSize(label);
    const float icon_sz = 10.5f * scale;
    const float pad_x = 11.0f * scale;
    const float gap = 6.0f * scale;
    const float width = pad_x + icon_sz + gap + text_sz.x + pad_x;

    ImVec2 p = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(width, height));
    const bool hovered = ImGui::IsItemHovered();

    dl->AddRectFilled(p, ImVec2(p.x + width, p.y + height), hovered ? kBgPrimaryHover : kBgPrimary, 4.0f);
    dl->AddRect(p, ImVec2(p.x + width, p.y + height), hovered ? IM_COL32(68, 68, 78, 255) : kBorderStrong, 4.0f);

    draw_vec_icon(dl, vec_icon::play, ImVec2(p.x + pad_x + icon_sz * 0.5f, p.y + height * 0.5f), icon_sz,
                  IM_COL32(255, 255, 255, 255));
    dl->AddText(ImVec2(p.x + pad_x + icon_sz + gap, p.y + (height - text_sz.y) * 0.5f), IM_COL32(255, 255, 255, 255),
                label);
    return clicked;
}

struct explorer_entry_t
{
    std::string name;
    std::string source;
    std::filesystem::path disk_path;
};

std::vector<explorer_entry_t> collect_explorer_scripts()
{
    std::vector<explorer_entry_t> out;
    if (!Shared::workspace_folder.empty())
    {
        std::error_code ec;
        if (std::filesystem::exists(Shared::workspace_folder, ec))
        {
            for (const auto& entry : std::filesystem::directory_iterator(Shared::workspace_folder, ec))
            {
                if (!entry.is_regular_file(ec))
                    continue;
                std::string ext = entry.path().extension().string();
                std::transform(ext.begin(), ext.end(), ext.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (ext == ".lua" || ext == ".luau")
                    out.push_back({entry.path().filename().string(), {}, entry.path()});
            }
        }
    }
    for (int i = 0; i < IM_ARRAYSIZE(script_labels); ++i)
        out.push_back({script_labels[i], script_sources[i], {}});
    return out;
}

// ── Script browser (ScriptBlox) ─────────────────────────────────────────────
// Provider queries run on detached worker threads; results are published into
// a mutex-guarded snapshot that the render thread copies once per frame.
struct browser_script_t
{
    std::string title;
    std::string game;
    std::string author;
    std::string slug;
    std::string source;
    std::string image_url;
    int views = 0;
    int likes = 0;
    bool verified = false;
    bool key = false;
    bool keyless = false;
    bool patched = false;
};

struct browser_state_t
{
    std::mutex mutex;
    std::vector<browser_script_t> items;
    bool loading = false;
    std::string error;
    unsigned long long generation = 0;
    std::string query;
    int next_page = 1;
    int total_pages = 1;
    std::unordered_map<std::string, bool> seen;
};

browser_state_t& browser_state()
{
    static browser_state_t state;
    return state;
}

std::string browser_url_encode(const std::string& value)
{
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size() * 3);
    for (const unsigned char c : value)
    {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.' || c == '~')
            out.push_back(static_cast<char>(c));
        else
        {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 0x0F]);
        }
    }
    return out;
}

bool browser_http_get(const std::string& url, std::string& body, std::string& error)
{
    const cpr::Response response = cpr::Get(
        cpr::Url{url},
        cpr::Header{{"User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) "
                                   "Chrome/131.0.0.0 Safari/537.36"},
                    {"Accept", "application/json,text/html;q=0.9,*/*;q=0.8"},
                    {"Accept-Language", "en-US,en;q=0.9"}},
        cpr::Timeout{20000});
    if (response.status_code != 200)
    {
        error = "HTTP " + std::to_string(response.status_code);
        return false;
    }
    body = response.text;
    return true;
}

struct browser_thumb_t
{
    void* srv = nullptr;
    int width = 0;
    int height = 0;
    int state = 0; // 1 = loading, 2 = ready, 3 = failed
};

std::mutex& browser_thumb_mutex()
{
    static std::mutex mutex;
    return mutex;
}

std::unordered_map<std::string, browser_thumb_t>& browser_thumbs()
{
    static std::unordered_map<std::string, browser_thumb_t> cache;
    return cache;
}

bool browser_thumb_ready(const std::string& url, void*& srv)
{
    if (url.empty())
        return false;
    std::lock_guard<std::mutex> lock(browser_thumb_mutex());
    const auto it = browser_thumbs().find(url);
    if (it == browser_thumbs().end() || it->second.state != 2 || !it->second.srv)
        return false;
    srv = it->second.srv;
    return true;
}

void browser_fetch_thumbnails(std::vector<std::string> urls)
{
    for (const std::string& url : urls)
    {
        {
            std::lock_guard<std::mutex> lock(browser_thumb_mutex());
            if (browser_thumbs().size() >= 120)
                break;
            const auto inserted = browser_thumbs().emplace(url, browser_thumb_t{});
            if (!inserted.second)
                continue;
            inserted.first->second.state = 1;
        }

        std::string body;
        std::string error;
        void* srv = nullptr;
        int width = 0;
        int height = 0;
        if (browser_http_get(url, body, error) && !body.empty() && Drawing::g_UploadImageFn)
            srv = Drawing::g_UploadImageFn(body.data(), body.size(), &width, &height);

        std::lock_guard<std::mutex> lock(browser_thumb_mutex());
        const auto it = browser_thumbs().find(url);
        if (it == browser_thumbs().end())
        {
            if (srv && Drawing::g_ReleaseImageFn)
                Drawing::g_ReleaseImageFn(srv);
            continue;
        }
        it->second.srv = srv;
        it->second.width = width;
        it->second.height = height;
        it->second.state = srv ? 2 : 3;
    }
}

std::string browser_json_string(const nlohmann::json& object, const char* key)
{
    const auto it = object.find(key);
    if (it == object.end() || !it->is_string())
        return {};
    return it->get<std::string>();
}

int browser_json_int(const nlohmann::json& object, const char* key)
{
    const auto it = object.find(key);
    if (it == object.end() || !it->is_number())
        return 0;
    return it->get<int>();
}

bool browser_json_bool(const nlohmann::json& object, const char* key)
{
    const auto it = object.find(key);
    if (it == object.end() || !it->is_boolean())
        return false;
    return it->get<bool>();
}

std::string browser_count_label(int value)
{
    char buffer[32];
    if (value >= 1000000)
        snprintf(buffer, sizeof(buffer), "%.1fM", static_cast<double>(value) / 1000000.0);
    else if (value >= 1000)
        snprintf(buffer, sizeof(buffer), "%.1fK", static_cast<double>(value) / 1000.0);
    else
        snprintf(buffer, sizeof(buffer), "%d", value);
    return buffer;
}

std::string browser_tab_name(const std::string& title)
{
    std::string name;
    name.reserve(title.size());
    for (const char c : title)
    {
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|' ||
            c == '\n' || c == '\r' || c == '\t')
            name.push_back('_');
        else
            name.push_back(c);
        if (name.size() >= 48)
            break;
    }
    while (!name.empty() && name.back() == ' ')
        name.pop_back();
    if (name.empty())
        name = "script";
    return name + ".lua";
}

std::vector<browser_script_t> browser_parse_scriptblox(const std::string& body, std::string& error, int& total_pages)
{
    total_pages = 1;
    const nlohmann::json root = nlohmann::json::parse(body, nullptr, false);
    if (root.is_discarded())
    {
        error = "Invalid ScriptBlox response";
        return {};
    }

    const auto result = root.find("result");
    if (result == root.end() || !result->is_object())
    {
        error = "ScriptBlox returned no results";
        return {};
    }
    const auto scripts = result->find("scripts");
    if (scripts == result->end() || !scripts->is_array())
    {
        error = "ScriptBlox returned no results";
        return {};
    }

    const auto total = result->find("totalPages");
    if (total != result->end() && total->is_number())
        total_pages = (std::max)(1, total->get<int>());

    std::vector<browser_script_t> out;
    out.reserve(scripts->size());
    for (const auto& item : *scripts)
    {
        if (!item.is_object())
            continue;
        browser_script_t script;
        script.title = browser_json_string(item, "title");
        if (script.title.empty())
            script.title = "Untitled";
        script.slug = browser_json_string(item, "slug");
        const auto game = item.find("game");
        if (game != item.end() && game->is_object())
            script.game = browser_json_string(*game, "name");
        script.views = browser_json_int(item, "views");
        script.likes = browser_json_int(item, "likeCount");
        script.verified = browser_json_bool(item, "verified");
        script.key = browser_json_bool(item, "key");
        script.patched = browser_json_bool(item, "isPatched");
        script.keyless = browser_json_bool(item, "keyless") || !script.key;
        script.source = browser_json_string(item, "script");

        std::string image = browser_json_string(item, "image");
        if (image.empty() && game != item.end() && game->is_object())
            image = browser_json_string(*game, "imageUrl");
        if (!image.empty())
        {
            if (image.rfind("http", 0) == 0)
                script.image_url = image;
            else if (image[0] == '/')
                script.image_url = "https://scriptblox.com" + image;
            else
                script.image_url = "https://scriptblox.com/" + image;
        }

        const auto credits = item.find("credits");
        if (credits != item.end() && credits->is_array() && !credits->empty() && (*credits)[0].is_string())
            script.author = (*credits)[0].get<std::string>();
        if (script.source.empty() && !script.slug.empty())
            script.source = "loadstring(game:HttpGet(\"https://scriptblox.com/raw/" + script.slug + "\"))()";
        out.push_back(std::move(script));
    }
    return out;
}

std::vector<browser_script_t> browser_fetch(const std::string& query, int page, std::string& error, int& total_pages)
{
    total_pages = 1;
    std::string body;
    std::string url;
    if (query.empty())
        url = "https://scriptblox.com/api/script/fetch?page=" + std::to_string(page);
    else
        url = "https://scriptblox.com/api/script/search?q=" + browser_url_encode(query) +
              "&page=" + std::to_string(page) + "&mode=free";
    if (!browser_http_get(url, body, error))
        return {};
    return browser_parse_scriptblox(body, error, total_pages);
}

void browser_start_search(std::string query)
{
    browser_state_t& state = browser_state();
    unsigned long long generation = 0;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        generation = ++state.generation;
        state.loading = true;
        state.error.clear();
        state.items.clear();
        state.seen.clear();
        state.query = query;
        state.next_page = 1;
        state.total_pages = 1;
    }

    std::thread(
        [query = std::move(query), generation]()
        {
            std::string error;
            int total_pages = 1;
            std::vector<browser_script_t> items = browser_fetch(query, 1, error, total_pages);

            std::vector<std::string> images;
            images.reserve(items.size());
            for (const auto& item : items)
                if (!item.image_url.empty())
                    images.push_back(item.image_url);

            browser_state_t& state = browser_state();
            {
                std::lock_guard<std::mutex> lock(state.mutex);
                if (generation != state.generation)
                    return;
                state.items = std::move(items);
                for (const auto& item : state.items)
                    if (!item.slug.empty())
                        state.seen[item.slug] = true;
                state.error = std::move(error);
                state.loading = false;
                state.next_page = 2;
                state.total_pages = total_pages;
            }

            if (!images.empty())
                std::thread([images = std::move(images)]() { browser_fetch_thumbnails(std::move(images)); }).detach();
        })
        .detach();
}

void browser_start_load_more()
{
    browser_state_t& state = browser_state();
    std::string query;
    unsigned long long generation = 0;
    int page = 1;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.loading || state.next_page > state.total_pages)
            return;
        state.loading = true;
        query = state.query;
        generation = state.generation;
        page = state.next_page;
    }

    std::thread(
        [query = std::move(query), generation, page]()
        {
            std::string error;
            int total_pages = 1;
            std::vector<browser_script_t> fetched = browser_fetch(query, page, error, total_pages);

            std::vector<std::string> images;
            browser_state_t& state = browser_state();
            {
                std::lock_guard<std::mutex> lock(state.mutex);
                if (generation != state.generation)
                    return;
                for (auto& item : fetched)
                {
                    if (!item.slug.empty() && state.seen.find(item.slug) != state.seen.end())
                        continue;
                    if (!item.slug.empty())
                        state.seen[item.slug] = true;
                    if (!item.image_url.empty())
                        images.push_back(item.image_url);
                    state.items.push_back(std::move(item));
                }
                state.next_page = page + 1;
                state.total_pages = total_pages;
                if (state.items.empty() && !error.empty())
                    state.error = std::move(error);
                state.loading = false;
            }

            if (!images.empty())
                std::thread([images = std::move(images)]() { browser_fetch_thumbnails(std::move(images)); }).detach();
        })
        .detach();
}

float browser_badge(ImDrawList* dl, ImVec2 pos, const char* text, ImU32 fg, ImU32 bg, float scale)
{
    const ImVec2 size = ImGui::CalcTextSize(text);
    const float h = 17.0f * scale;
    const float w = size.x + 12.0f * scale;
    dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), bg, 4.0f);
    dl->AddText(ImVec2(pos.x + 6.0f * scale, pos.y + (h - size.y) * 0.5f), fg, text);
    return w + 5.0f * scale;
}

bool browser_button(const char* id, const char* label, float w, float h, bool primary, bool enabled = true)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(w, h));
    const bool hovered = ImGui::IsItemHovered() && enabled;

    if (primary)
        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h),
                          !enabled ? kBgPrimary : (hovered ? IM_COL32(74, 142, 235, 255) : IM_COL32(54, 118, 214, 255)),
                          5.0f);
    else
    {
        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), hovered ? kBgHover : kBgActive, 5.0f);
        dl->AddRect(p, ImVec2(p.x + w, p.y + h), hovered ? kBorderStrong : kBorder, 5.0f);
    }

    const ImVec2 text = ImGui::CalcTextSize(label);
    dl->AddText(ImVec2(p.x + (w - text.x) * 0.5f, p.y + (h - text.y) * 0.5f),
                enabled ? IM_COL32(255, 255, 255, 255) : kTextMuted, label);
    return clicked && enabled;
}
} // namespace

void module::core::graphics::ui::c_ui::draw()
{
    using namespace ImGui;

    // Drain any files opened from the background Win32 file dialog.
    {
        std::deque<pending_file_open_t> opened;
        {
            std::lock_guard<std::mutex> lk(file_open_mutex());
            opened.swap(file_open_queue());
        }
        for (auto& f : opened)
            add_tab(f.name, f.content);
    }

    static int active_view = 0; // 0 = Editor, 1 = Output, 2 = Settings, 3 = Script Browser
    static bool auto_scroll = true;
    static char log_filter[64] = "";
    static char explorer_filter[64] = "";
    static char browser_query[128] = "";
    static bool browser_loaded = false;
    static bool browser_scroll_reset = false;
    static std::vector<explorer_entry_t> cached_scripts;
    static auto last_scan = std::chrono::steady_clock::time_point{};

    const auto now = std::chrono::steady_clock::now();
    if (cached_scripts.empty() || now - last_scan > std::chrono::seconds(2))
    {
        cached_scripts = collect_explorer_scripts();
        last_scan = now;
    }

    const float scale = c_graphics::dpi_scale;
    const float topbar_h = 38.0f * scale;
    const float tabstrip_h = 34.0f * scale;
    const float bottombar_h = 40.0f * scale;
    const float sidebar_w = 210.0f * scale;

    SetNextWindowSizeConstraints(ImVec2(540.0f * scale, 320.0f * scale), ImVec2(FLT_MAX, FLT_MAX));

    static bool placed_once = false;
    if (!placed_once)
    {
        placed_once = true;
        ImGuiViewport* viewport = GetMainViewport();
        ImVec2 desired = ImVec2(820.0f * scale, 460.0f * scale);
        if (desired.x > viewport->WorkSize.x - 40.0f * scale)
            desired.x = ImMax(540.0f * scale, viewport->WorkSize.x - 40.0f * scale);
        if (desired.y > viewport->WorkSize.y - 40.0f * scale)
            desired.y = ImMax(320.0f * scale, viewport->WorkSize.y - 40.0f * scale);
        SetNextWindowSize(desired, ImGuiCond_Always);
        SetNextWindowPos(ImVec2(viewport->WorkPos.x + (viewport->WorkSize.x - desired.x) * 0.5f,
                                viewport->WorkPos.y + (viewport->WorkSize.y - desired.y) * 0.5f),
                         ImGuiCond_Always);
    }

    PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 1.0f));
    PushStyleColor(ImGuiCol_Border, ImVec4(0.176f, 0.176f, 0.200f, 1.0f));

    if (Begin("##Orion_root", nullptr,
              ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar))
    {
        ImDrawList* dl = GetWindowDrawList();
        const ImVec2 origin = GetWindowPos();
        const ImVec2 size = GetWindowSize();

        // ── Top Bar (38px) ──
        {
            const float btn_sz = 26.0f * scale;
            const float btn_y = origin.y + (topbar_h - btn_sz) * 0.5f;

            // Bold Orion wordmark (no decorative icon)
            ImFont* bold_font = GetIO().Fonts->Fonts.Size > 2 ? GetIO().Fonts->Fonts[2] : GetFont();
            const float brand_sz = bold_font->FontSize;
            dl->AddText(bold_font, brand_sz, ImVec2(origin.x + 14.0f * scale, origin.y + (topbar_h - brand_sz) * 0.5f),
                        kTextPrimary, ModuleInfo::BrandTitle);

            const float brand_w = bold_font->CalcTextSizeA(brand_sz, FLT_MAX, 0.0f, ModuleInfo::BrandTitle).x;
            const float ver_sz = GetFontSize() * 0.85f;
            const float ver_x = origin.x + 20.0f * scale + brand_w;
            dl->AddText(GetFont(), ver_sz, ImVec2(ver_x, origin.y + (topbar_h - ver_sz) * 0.5f), kTextSecondary,
                        ModuleInfo::VersionLabel);

            const std::string update_status = Updater::GetStatusMessage();
            if (!update_status.empty())
            {
                const float ver_w = GetFont()->CalcTextSizeA(ver_sz, FLT_MAX, 0.0f, ModuleInfo::VersionLabel).x;
                dl->AddText(GetFont(), ver_sz,
                            ImVec2(ver_x + ver_w + 8.0f * scale, origin.y + (topbar_h - ver_sz) * 0.5f),
                            IM_COL32(110, 220, 145, 255), update_status.c_str());
            }

            // Center nav using Hugeicons atlas (Editor, Output, Scripts, Settings)
            const float nav_gap = 4.0f * scale;
            const float nav_total = btn_sz * 4.0f + nav_gap * 3.0f;
            const float nav_x = origin.x + (size.x - nav_total) * 0.5f;

            SetCursorScreenPos(ImVec2(nav_x, btn_y));
            if (atlas_square_btn("##nav_editor", ICON_CODE, btn_sz, active_view == 0, "Editor"))
                active_view = 0;
            SetCursorScreenPos(ImVec2(nav_x + btn_sz + nav_gap, btn_y));
            if (atlas_square_btn("##nav_output", ICON_TERMINAL, btn_sz, active_view == 1, "Output"))
                active_view = 1;
            SetCursorScreenPos(ImVec2(nav_x + (btn_sz + nav_gap) * 2.0f, btn_y));
            if (icon_square_btn("##nav_scripts", vec_icon::browse, btn_sz, active_view == 3, "Script Browser"))
                active_view = 3;
            SetCursorScreenPos(ImVec2(nav_x + (btn_sz + nav_gap) * 3.0f, btn_y));
            if (atlas_square_btn("##nav_settings", ICON_SETTINGS, btn_sz, active_view == 2, "Settings"))
                active_view = 2;

            // Right window controls (minimize / close -> hide overlay)
            const float right_x = origin.x + size.x - 10.0f * scale - btn_sz * 2.0f - 2.0f * scale;
            SetCursorScreenPos(ImVec2(right_x, btn_y));
            if (icon_square_btn("##win_min", vec_icon::minimize, btn_sz, false, "Hide (Insert)", false))
                c_graphics::show_ui = false;
            SetCursorScreenPos(ImVec2(right_x + btn_sz + 2.0f * scale, btn_y));
            if (atlas_square_btn("##win_close", ICON_CLOSE, btn_sz, false, "Close"))
                c_graphics::show_ui = false;

            // Drag handle across the brand/empty topbar region
            SetCursorScreenPos(origin);
            InvisibleButton("##topbar_drag_l", ImVec2(nav_x - origin.x - 6.0f * scale, topbar_h));
            if (IsItemActive() && IsMouseDragging(ImGuiMouseButton_Left))
            {
                ImVec2 delta = GetIO().MouseDelta;
                SetWindowPos(ImVec2(origin.x + delta.x, origin.y + delta.y));
            }
            const float drag_r_start = nav_x + nav_total + 6.0f * scale;
            if (right_x > drag_r_start + 8.0f * scale)
            {
                SetCursorScreenPos(ImVec2(drag_r_start, origin.y));
                InvisibleButton("##topbar_drag_r", ImVec2(right_x - drag_r_start - 4.0f * scale, topbar_h));
                if (IsItemActive() && IsMouseDragging(ImGuiMouseButton_Left))
                {
                    ImVec2 delta = GetIO().MouseDelta;
                    SetWindowPos(ImVec2(origin.x + delta.x, origin.y + delta.y));
                }
            }

            dl->AddLine(ImVec2(origin.x, origin.y + topbar_h), ImVec2(origin.x + size.x, origin.y + topbar_h), kBorder,
                        1.0f);
        }

        const float body_y = origin.y + topbar_h;
        const float body_h = size.y - topbar_h;
        const bool show_sidebar = (active_view == 0);
        const float main_w = show_sidebar ? ImMax(200.0f * scale, size.x - sidebar_w) : size.x;

        // ── Main Left Pane ──
        SetCursorScreenPos(ImVec2(origin.x, body_y));
        BeginChild("##main_pane", ImVec2(main_w, body_h), false, ImGuiWindowFlags_NoScrollbar);
        {
            ImDrawList* mdl = GetWindowDrawList();
            const ImVec2 m_org = GetWindowPos();

            if (active_view == 0)
            {
                // Custom 34px Tab Strip with Lua logo
                BeginChild("##tabstrip", ImVec2(main_w, tabstrip_h), false,
                           ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_HorizontalScrollbar);
                {
                    ImDrawList* tdl = GetWindowDrawList();
                    float tx = GetWindowPos().x;
                    const float ty = GetWindowPos().y;
                    int tab_to_close = -1;

                    for (int i = 0; i < static_cast<int>(editor_tabs.size()); ++i)
                    {
                        const bool is_active = (i == active_tab);
                        const std::string& label = editor_tabs[i].name;
                        const ImVec2 tsz = CalcTextSize(label.c_str());
                        const float logo_r = 5.5f * scale;
                        const float pad_l = 10.0f * scale;
                        const float close_w = editor_tabs.size() > 1 ? 18.0f * scale : 0.0f;
                        const float tab_w = pad_l + logo_r * 2.0f + 7.0f * scale + tsz.x + 8.0f * scale + close_w;

                        SetCursorScreenPos(ImVec2(tx, ty));
                        char tab_id[32];
                        snprintf(tab_id, sizeof(tab_id), "##tab_%d", i);
                        if (InvisibleButton(tab_id, ImVec2(tab_w - close_w, tabstrip_h)))
                            active_tab = i;
                        const bool tab_hov = IsItemHovered();

                        if (is_active || tab_hov)
                            tdl->AddRectFilled(ImVec2(tx, ty), ImVec2(tx + tab_w, ty + tabstrip_h), kBgSurface);

                        draw_lua_logo(tdl, ImVec2(tx + pad_l + logo_r, ty + tabstrip_h * 0.5f), logo_r,
                                      is_active ? kBlue : kTextMuted);
                        tdl->AddText(
                            ImVec2(tx + pad_l + logo_r * 2.0f + 7.0f * scale, ty + (tabstrip_h - tsz.y) * 0.5f),
                            is_active ? kTextPrimary : kTextMuted, label.c_str());

                        if (editor_tabs.size() > 1)
                        {
                            const float cx = tx + tab_w - close_w;
                            SetCursorScreenPos(ImVec2(cx, ty + (tabstrip_h - 18.0f * scale) * 0.5f));
                            char close_id[32];
                            snprintf(close_id, sizeof(close_id), "##tabx_%d", i);
                            if (InvisibleButton(close_id, ImVec2(16.0f * scale, 18.0f * scale)))
                                tab_to_close = i;
                            const bool x_hov = IsItemHovered();
                            draw_vec_icon(tdl, vec_icon::close, ImVec2(cx + 8.0f * scale, ty + tabstrip_h * 0.5f),
                                          8.0f * scale, x_hov ? kTextPrimary : kTextMuted);
                        }

                        tdl->AddLine(ImVec2(tx + tab_w, ty), ImVec2(tx + tab_w, ty + tabstrip_h), kBorder, 1.0f);
                        tx += tab_w;
                    }

                    // "+" add tab button
                    const float add_w = 34.0f * scale;
                    SetCursorScreenPos(ImVec2(tx, ty));
                    if (InvisibleButton("##tab_add", ImVec2(add_w, tabstrip_h)))
                        add_tab();
                    const bool add_hov = IsItemHovered();
                    if (add_hov)
                        tdl->AddRectFilled(ImVec2(tx, ty), ImVec2(tx + add_w, ty + tabstrip_h), kBgSurface);
                    const ImVec2 plus_sz = CalcTextSize("+");
                    tdl->AddText(ImVec2(tx + (add_w - plus_sz.x) * 0.5f, ty + (tabstrip_h - plus_sz.y) * 0.5f),
                                 add_hov ? kTextPrimary : kTextMuted, "+");

                    if (tab_to_close != -1)
                        close_tab(tab_to_close);
                }
                EndChild();

                mdl->AddLine(ImVec2(m_org.x, m_org.y + tabstrip_h), ImVec2(m_org.x + main_w, m_org.y + tabstrip_h),
                             kBorder, 1.0f);

                // Full-bleed Code Editor (Consolas if loaded)
                const float editor_h = body_h - tabstrip_h - bottombar_h;
                SetCursorScreenPos(ImVec2(m_org.x, m_org.y + tabstrip_h + 1.0f));
                ImFont* mono = GetIO().Fonts->Fonts.Size > 1 ? GetIO().Fonts->Fonts[1] : nullptr;
                if (mono)
                    PushFont(mono);
                if (active_tab >= 0 && active_tab < static_cast<int>(editor_tabs.size()))
                    editor_tabs[active_tab].editor.Render("##editor", ImVec2(main_w, editor_h - 1.0f), false);
                if (mono)
                    PopFont();

                // Bottom Bar (40px)
                const float bbar_y = m_org.y + body_h - bottombar_h;
                mdl->AddLine(ImVec2(m_org.x, bbar_y), ImVec2(m_org.x + main_w, bbar_y), kBorder, 1.0f);

                const float act_sz = 28.0f * scale;
                const float act_y = bbar_y + (bottombar_h - act_sz) * 0.5f;

                // Right action buttons: [▶ Execute] [Trash] [Clipboard] [Open] [Save]
                const float gap = 5.0f * scale;
                const float exec_w =
                    11.0f * scale + 10.5f * scale + 6.0f * scale + CalcTextSize("Execute").x + 11.0f * scale;
                const float total_act_w = exec_w + (act_sz + gap) * 4.0f;
                float ax = m_org.x + main_w - 10.0f * scale - total_act_w;

                SetCursorScreenPos(ImVec2(ax, act_y));
                if (execute_primary_btn("##act_exec", act_sz, scale) && active_tab >= 0 &&
                    active_tab < static_cast<int>(editor_tabs.size()))
                {
                    execute_script(editor_tabs[active_tab].editor.GetText());
                }
                ax += exec_w + gap;

                SetCursorScreenPos(ImVec2(ax, act_y));
                if (icon_square_btn("##act_clear", vec_icon::trash, act_sz, false, "Clear") && active_tab >= 0 &&
                    active_tab < static_cast<int>(editor_tabs.size()))
                {
                    editor_tabs[active_tab].editor.SetText("");
                }
                ax += act_sz + gap;

                SetCursorScreenPos(ImVec2(ax, act_y));
                if (icon_square_btn("##act_clip", vec_icon::clipboard, act_sz, false, "Execute Clipboard"))
                {
                    const char* clip = GetClipboardText();
                    if (clip)
                        execute_script(clip);
                }
                ax += act_sz + gap;

                SetCursorScreenPos(ImVec2(ax, act_y));
                if (icon_square_btn("##act_open", vec_icon::folder, act_sz, false, "Open File"))
                    launch_open_file_dialog();
                ax += act_sz + gap;

                SetCursorScreenPos(ImVec2(ax, act_y));
                if (icon_square_btn("##act_save", vec_icon::save, act_sz, false, "Save File") && active_tab >= 0 &&
                    active_tab < static_cast<int>(editor_tabs.size()))
                {
                    launch_save_file_dialog(editor_tabs[active_tab].name, editor_tabs[active_tab].editor.GetText());
                }
            }
            else if (active_view == 1)
            {
                // Output toolbar (34px): filter on left, Auto scroll + Copy + Clear right-aligned
                const float bar_pad = 10.0f * scale;
                const float btn_w = 56.0f * scale;
                const float btn_h = 24.0f * scale;
                const float gap = 8.0f * scale;
                const float chk_w = GetFrameHeight() + GetStyle().ItemInnerSpacing.x + CalcTextSize("Auto scroll").x;
                const float right_group_w = chk_w + gap + btn_w + gap + btn_w;
                const float right_start_x = m_org.x + main_w - bar_pad - right_group_w;
                const float ctrl_y = m_org.y + (tabstrip_h - btn_h) * 0.5f;

                SetCursorScreenPos(ImVec2(m_org.x + bar_pad, ctrl_y));
                SetNextItemWidth(
                    ImMax(120.0f * scale, ImMin(220.0f * scale, right_start_x - (m_org.x + bar_pad) - gap)));
                InputTextWithHint("##log_filter", "Filter output...", log_filter, sizeof(log_filter));

                SetCursorScreenPos(ImVec2(right_start_x, m_org.y + (tabstrip_h - GetFrameHeight()) * 0.5f));
                Checkbox("Auto scroll", &auto_scroll);

                SetCursorScreenPos(ImVec2(right_start_x + chk_w + gap, ctrl_y));
                if (Button("Copy", ImVec2(btn_w, btn_h)))
                {
                    const auto& logs = log_mgr.snapshot();
                    std::string out;
                    for (const auto& l : logs)
                    {
                        out += l.content;
                        out += '\n';
                    }
                    SetClipboardText(out.c_str());
                }

                SetCursorScreenPos(ImVec2(right_start_x + chk_w + gap + btn_w + gap, ctrl_y));
                if (Button("Clear", ImVec2(btn_w, btn_h)))
                    log_mgr.clear_log_info();

                mdl->AddLine(ImVec2(m_org.x, m_org.y + tabstrip_h), ImVec2(m_org.x + main_w, m_org.y + tabstrip_h),
                             kBorder, 1.0f);

                SetCursorScreenPos(ImVec2(m_org.x, m_org.y + tabstrip_h + 1.0f));
                PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * scale, 10.0f * scale));
                PushStyleVar(ImGuiStyleVar_ScrollbarSize, 10.0f * scale);
                PushStyleColor(ImGuiCol_ScrollbarBg, ImVec4(0.03f, 0.03f, 0.04f, 1.0f));
                PushStyleColor(ImGuiCol_ScrollbarGrab, ImVec4(0.24f, 0.25f, 0.29f, 1.0f));
                PushStyleColor(ImGuiCol_ScrollbarGrabHovered, ImVec4(0.36f, 0.38f, 0.44f, 1.0f));
                if (BeginChild("##log_scroll", ImVec2(main_w, body_h - tabstrip_h - 3.0f), false,
                               ImGuiWindowFlags_HorizontalScrollbar | ImGuiWindowFlags_AlwaysHorizontalScrollbar |
                                   ImGuiWindowFlags_AlwaysUseWindowPadding))
                {
                    ImFont* mono = GetIO().Fonts->Fonts.Size > 1 ? GetIO().Fonts->Fonts[1] : nullptr;
                    if (mono)
                        PushFont(mono);
                    const auto& logs = log_mgr.snapshot();
                    const bool has_filter = log_filter[0] != '\0';
                    for (const auto& l : logs)
                    {
                        if (!l.visible)
                            continue;
                        if (has_filter && !contains_icase(l.content, log_filter))
                            continue;
                        PushStyleColor(ImGuiCol_Text, l.color);
                        TextUnformatted(l.content.c_str());
                        PopStyleColor();
                    }
                    if (auto_scroll && GetScrollY() >= GetScrollMaxY() - 10.0f)
                        SetScrollHereY(1.0f);
                    if (mono)
                        PopFont();
                }
                EndChild();
                PopStyleColor(3);
                PopStyleVar(2);
            }
            else if (active_view == 2)
            {
                // Settings View
                PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(22.0f * scale, 18.0f * scale));
                BeginChild("##settings_scroll", ImVec2(main_w, body_h), false, ImGuiWindowFlags_AlwaysUseWindowPadding);
                {
                    const float content_w = GetContentRegionAvail().x;
                    Text("Toggle overlay");
                    SameLine(content_w - 115.0f * scale);
                    TextDisabled("Insert / End / F2");
                    Separator();
                    Spacing();

                    bool afk = antiafk::enabled.load();
                    Text("Anti-AFK");
                    SameLine(content_w - 24.0f * scale);
                    if (Checkbox("##antiafk", &afk))
                        antiafk::set_enabled(afk);
                    TextDisabled("Prevent idle disconnect while in game");
                    Separator();
                    Spacing();

                    bool autoexec_enabled = FeatureGates::AutoExecEnabled();
                    Text("Auto-exec scripts");
                    SameLine(content_w - 24.0f * scale);
                    if (Checkbox("##autoexec_enabled", &autoexec_enabled))
                        FeatureGates::SetAutoExecEnabled(autoexec_enabled);
                    TextDisabled("Run .txt/.lua/.luau files from the autoexec folder on game join");
                    Separator();
                    Spacing();

                    bool internal_ui = FeatureGates::InternalUI();
                    Text("Internal UI");
                    SameLine(content_w - 24.0f * scale);
                    if (Checkbox("##internal_ui", &internal_ui))
                        FeatureGates::SetInternalUIEnabled(internal_ui);
                    TextDisabled("Show overlay UI (creates internal-ui.off when disabled)");
                    Separator();
                    Spacing();

                    bool logs_enabled = FeatureGates::Logs();
                    Text("Diagnostic logs");
                    SameLine(content_w - 24.0f * scale);
                    if (Checkbox("##logs_enabled", &logs_enabled))
                        FeatureGates::SetLogsEnabled(logs_enabled);
                    TextDisabled("Write diagnostic logs to disk");
                    Separator();
                    Spacing();

                    bool oth_enabled = FeatureGates::OthEnabled();
                    Text("OTH library");
                    SameLine(content_w - 24.0f * scale);
                    if (Checkbox("##oth_enabled", &oth_enabled))
                        FeatureGates::SetOthEnabled(oth_enabled);
                    TextDisabled("Applies next inject / teleport; hookfunction stays enabled");
                    Separator();
                    Spacing();

                    bool raknet_enabled = FeatureGates::RaknetEnabled();
                    Text("RakNet library");
                    SameLine(content_w - 24.0f * scale);
                    if (Checkbox("##raknet_enabled", &raknet_enabled))
                        FeatureGates::SetRaknetEnabled(raknet_enabled);
                    TextDisabled("Applies next inject / teleport; packet hooks stay off when disabled");
                    Separator();
                    Spacing();

                    // Emulator settings through the module <-> emulator ABI.
                    // The emulator owns the flag table; this panel only reads
                    // and writes it, so the two processes never share state.
                    if (const Orion::emu_api::Api* emuApi = EmuBridge::Api())
                    {
                        Text("Emulator");
                        SameLine(content_w - 24.0f * scale);
                        TextDisabled(emuApi->build ? emuApi->build : "attached");
                        Separator();
                        Spacing();
                        for (uint32_t i = 0; i < emuApi->flag_count; ++i)
                        {
                            const Orion::emu_api::FlagInfo& flag = emuApi->flags[i];
                            if (!flag.name)
                                continue;
                            const int value = emuApi->flag_get(flag.name);
                            bool on = value > 0;
                            PushID(flag.name);
                            if (Checkbox("##emu_flag", &on))
                                emuApi->flag_set(flag.name, on ? 1 : 0);
                            PopID();
                            SameLine();
                            Text(flag.name);
                            if (flag.effect == Orion::emu_api::Effect::NextAttach)
                            {
                                SameLine();
                                TextDisabled("(next launch)");
                            }
                            if (flag.note && flag.note[0] && IsItemHovered())
                                SetTooltip(flag.note);
                        }
                        if (Button("Open console", ImVec2(110.0f * scale, 26.0f * scale)))
                            emuApi->console(1);
                        SameLine();
                        if (Button("Close console", ImVec2(110.0f * scale, 26.0f * scale)))
                            emuApi->console(0);
                        static char hwidProfile[256] = {};
                        SetNextItemWidth(content_w - 80.0f * scale);
                        InputTextWithHint("##hwid_profile", "HWID profile", hwidProfile, sizeof(hwidProfile));
                        SameLine();
                        if (Button("Apply", ImVec2(72.0f * scale, 26.0f * scale)) && hwidProfile[0])
                            emuApi->seed_set(hwidProfile);
                        static char emuStatus[4096] = {};
                        if (emuApi->status && emuApi->status(emuStatus, sizeof(emuStatus)) > 0)
                        {
                            Separator();
                            TextWrapped(emuStatus);
                        }
                        Separator();
                        Spacing();
                    }
                    else
                    {
                        Text("Emulator");
                        SameLine(content_w - 24.0f * scale);
                        TextDisabled("not attached");
                        Separator();
                        Spacing();
                    }

                    bool auto_update = FeatureGates::AutoUpdateEnabled();
                    Text("Auto-update");
                    SameLine(content_w - 24.0f * scale);
                    if (Checkbox("##auto_update", &auto_update))
                    {
                        FeatureGates::SetAutoUpdateEnabled(auto_update);
                        if (auto_update && Updater::IsUpdateAvailable() && !Updater::IsUpdating())
                            Updater::TriggerUpdate();
                    }
                    TextDisabled("Automatically download new builds on startup");
                    Separator();
                    Spacing();

                    const bool update_avail = Updater::IsUpdateAvailable();
                    const bool updating = Updater::IsUpdating();
                    const std::string upd_msg = Updater::GetStatusMessage();
                    Text("Module update");
                    if (updating)
                    {
                        SameLine(content_w - 90.0f * scale);
                        TextDisabled("Updating...");
                    }
                    else if (update_avail)
                    {
                        SameLine(content_w - 72.0f * scale);
                        if (Button("Update", ImVec2(72.0f * scale, 26.0f * scale)))
                            Updater::TriggerUpdate();
                    }
                    else
                    {
                        SameLine(content_w - 72.0f * scale);
                        if (Button("Check", ImVec2(72.0f * scale, 26.0f * scale)))
                            Updater::TriggerUpdate(false);
                    }
                    TextDisabled(upd_msg.empty() ? "Up to date" : upd_msg.c_str());
                    Separator();
                    Spacing();

                    Text("Unload module");
                    SameLine(content_w - 72.0f * scale);
                    PushStyleColor(ImGuiCol_Text, ImVec4(0.973f, 0.318f, 0.286f, 1.0f));
                    if (Button("Unload", ImVec2(72.0f * scale, 26.0f * scale)))
                        exit(0);
                    PopStyleColor();
                    TextDisabled("Detach and exit process");
                }
                EndChild();
                PopStyleVar();
            }
            else
            {
                // ── Script Browser (ScriptBlox) ──
                static int browser_filter = 0; // 0 = All, 1 = Keyless, 2 = Verified, 3 = Key System
                const float bpad = 12.0f * scale;
                ImDrawList* bdl = GetWindowDrawList();
                const ImVec2 b_org = GetWindowPos();

                // Search + refresh
                const float control_h = 26.0f * scale;
                const float control_y = b_org.y + (tabstrip_h - control_h) * 0.5f;
                const float refresh_sz = control_h;
                const float refresh_x = b_org.x + main_w - bpad - refresh_sz;
                const float search_x = b_org.x + bpad;
                const float search_w = ImMax(120.0f * scale, refresh_x - 8.0f * scale - search_x);
                SetCursorScreenPos(ImVec2(search_x, b_org.y + (tabstrip_h - 24.0f * scale) * 0.5f));
                SetNextItemWidth(search_w);
                const bool submit = InputTextWithHint("##browser_search", "Search ScriptBlox...", browser_query,
                                                      sizeof(browser_query), ImGuiInputTextFlags_EnterReturnsTrue);

                SetCursorScreenPos(ImVec2(refresh_x, control_y));
                const bool refresh_clicked =
                    icon_square_btn("##browser_refresh", vec_icon::refresh, refresh_sz, false, "Refresh", false);

                if (!browser_loaded)
                {
                    browser_loaded = true;
                    browser_scroll_reset = true;
                    browser_start_search(browser_query);
                }
                if (submit)
                {
                    browser_scroll_reset = true;
                    browser_start_search(browser_query);
                }
                else if (refresh_clicked)
                {
                    browser_scroll_reset = true;
                    browser_start_search(browser_query);
                }

                // Filter chips row
                const float filter_row_h = 30.0f * scale;
                const float chip_h = 22.0f * scale;
                const float chip_y = b_org.y + tabstrip_h + (filter_row_h - chip_h) * 0.5f;
                const char* filter_labels[4] = {"All", "Keyless", "Verified", "Key System"};
                float chip_x = b_org.x + bpad;
                for (int f = 0; f < 4; ++f)
                {
                    const ImVec2 label = CalcTextSize(filter_labels[f]);
                    const float chip_w = label.x + 20.0f * scale;
                    SetCursorScreenPos(ImVec2(chip_x, chip_y));
                    char chip_id[32];
                    snprintf(chip_id, sizeof(chip_id), "##browser_filter_%d", f);
                    const bool clicked = InvisibleButton(chip_id, ImVec2(chip_w, chip_h));
                    const bool hovered = IsItemHovered();
                    const bool active = browser_filter == f;
                    bdl->AddRectFilled(ImVec2(chip_x, chip_y), ImVec2(chip_x + chip_w, chip_y + chip_h),
                                       active ? IM_COL32(36, 42, 54, 255) : (hovered ? kBgHover : kBgSurface), 11.0f);
                    bdl->AddRect(ImVec2(chip_x, chip_y), ImVec2(chip_x + chip_w, chip_y + chip_h),
                                 active ? IM_COL32(72, 84, 104, 255) : kBorder, 11.0f);
                    bdl->AddText(ImVec2(chip_x + (chip_w - label.x) * 0.5f, chip_y + (chip_h - label.y) * 0.5f),
                                 active ? kTextPrimary : kTextSecondary, filter_labels[f]);
                    if (clicked && browser_filter != f)
                    {
                        browser_filter = f;
                        browser_scroll_reset = true;
                        browser_start_search(browser_query);
                    }
                    chip_x += chip_w + 6.0f * scale;
                }

                bdl->AddLine(ImVec2(b_org.x, b_org.y + tabstrip_h), ImVec2(b_org.x + main_w, b_org.y + tabstrip_h),
                             kBorder, 1.0f);
                bdl->AddLine(ImVec2(b_org.x, b_org.y + tabstrip_h + filter_row_h),
                             ImVec2(b_org.x + main_w, b_org.y + tabstrip_h + filter_row_h), kBorder, 1.0f);

                browser_state_t& bstate = browser_state();
                std::vector<browser_script_t> items;
                bool loading = false;
                std::string error;
                int next_page = 1;
                int total_pages = 1;
                {
                    std::lock_guard<std::mutex> lock(bstate.mutex);
                    items = bstate.items;
                    loading = bstate.loading;
                    error = bstate.error;
                    next_page = bstate.next_page;
                    total_pages = bstate.total_pages;
                }

                const float list_top = b_org.y + tabstrip_h + filter_row_h + 1.0f;
                SetCursorScreenPos(ImVec2(b_org.x, list_top));
                PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(bpad, 10.0f * scale));
                PushStyleVar(ImGuiStyleVar_ScrollbarSize, 10.0f * scale);
                PushStyleColor(ImGuiCol_ScrollbarBg, ImVec4(0.03f, 0.03f, 0.04f, 1.0f));
                PushStyleColor(ImGuiCol_ScrollbarGrab, ImVec4(0.24f, 0.25f, 0.29f, 1.0f));
                PushStyleColor(ImGuiCol_ScrollbarGrabHovered, ImVec4(0.36f, 0.38f, 0.44f, 1.0f));
                BeginChild("##browser_scroll", ImVec2(main_w, body_h - tabstrip_h - filter_row_h - 3.0f), false,
                           ImGuiWindowFlags_AlwaysUseWindowPadding);
                {
                    ImDrawList* ldl = GetWindowDrawList();
                    if (browser_scroll_reset)
                    {
                        SetScrollY(0.0f);
                        browser_scroll_reset = false;
                    }
                    const float avail_w = GetContentRegionAvail().x;

                    auto passes_filter = [&](const browser_script_t& item)
                    {
                        switch (browser_filter)
                        {
                        case 1:
                            return item.keyless;
                        case 2:
                            return item.verified;
                        case 3:
                            return item.key;
                        default:
                            return true;
                        }
                    };

                    std::vector<size_t> visible;
                    visible.reserve(items.size());
                    for (size_t i = 0; i < items.size(); ++i)
                        if (passes_filter(items[i]))
                            visible.push_back(i);

                    if (loading && items.empty())
                    {
                        const int dots = static_cast<int>(GetTime() * 2.0) % 4;
                        std::string text = "Searching";
                        text.append(static_cast<size_t>(dots), '.');
                        TextDisabled("%s", text.c_str());
                    }
                    else if (!error.empty() && items.empty())
                    {
                        PushStyleColor(ImGuiCol_Text, ImVec4(0.973f, 0.318f, 0.286f, 1.0f));
                        TextWrapped("%s", error.c_str());
                        PopStyleColor();
                        Spacing();
                        if (Button("Retry", ImVec2(80.0f * scale, 24.0f * scale)))
                        {
                            browser_scroll_reset = true;
                            browser_start_search(browser_query);
                        }
                    }
                    else if (items.empty())
                    {
                        TextDisabled("No scripts found. Type a query and press Enter.");
                    }
                    else if (visible.empty())
                    {
                        TextDisabled("No scripts match this filter.");
                        Spacing();
                        if (Button("Clear filter", ImVec2(100.0f * scale, 24.0f * scale)))
                        {
                            browser_filter = 0;
                            browser_scroll_reset = true;
                            browser_start_search(browser_query);
                        }
                        if (next_page <= total_pages)
                        {
                            SameLine();
                            if (Button(loading ? "Loading..." : "Load more", ImVec2(100.0f * scale, 24.0f * scale)) &&
                                !loading)
                                browser_start_load_more();
                        }
                    }
                    else
                    {
                        char status[96];
                        snprintf(status, sizeof(status), "%d scripts  ·  ScriptBlox%s",
                                 static_cast<int>(visible.size()), loading ? "  ·  loading..." : "");
                        TextDisabled("%s", status);
                        Spacing();

                        const int cols = avail_w >= 860.0f * scale ? 4 : (avail_w >= 620.0f * scale ? 3 : 2);
                        const float gap = 10.0f * scale;
                        const float tile_w = (avail_w - gap * (cols - 1)) / cols;
                        const float img_pad = 8.0f * scale;
                        const float img_w = tile_w - img_pad * 2.0f;
                        const float img_h = img_w * 0.5625f;
                        const float tile_h = img_h + 90.0f * scale;
                        const float img_round = 7.0f * scale;

                        const ImVec2 grid_origin = GetCursorScreenPos();
                        float row_y = grid_origin.y;
                        for (size_t v = 0; v < visible.size(); v += cols)
                        {
                            for (int c = 0; c < cols && v + c < visible.size(); ++c)
                            {
                                const size_t i = visible[v + c];
                                const browser_script_t& item = items[i];
                                const ImVec2 p(grid_origin.x + c * (tile_w + gap), row_y);
                                const ImVec2 e(p.x + tile_w, p.y + tile_h);
                                const bool hovered = IsMouseHoveringRect(p, e) && IsWindowHovered();

                                ldl->AddRectFilled(p, e, hovered ? kBgHover : kBgSurface, 10.0f);
                                ldl->AddRect(p, e, hovered ? kBorderStrong : kBorder, 10.0f);

                                const ImVec2 img_min(p.x + img_pad, p.y + img_pad);
                                const ImVec2 img_max(img_min.x + img_w, img_min.y + img_h);
                                void* srv = nullptr;
                                if (browser_thumb_ready(item.image_url, srv))
                                {
                                    ldl->AddImageRounded(reinterpret_cast<ImTextureID>(srv), img_min, img_max,
                                                         ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), IM_COL32_WHITE,
                                                         img_round);
                                }
                                else
                                {
                                    ldl->AddRectFilled(img_min, img_max, IM_COL32(30, 22, 44, 255), img_round);
                                    ImFont* mark_src =
                                        GetIO().Fonts->Fonts.Size > 2 ? GetIO().Fonts->Fonts[2] : GetFont();
                                    const float mark_sz = 26.0f * scale;
                                    const ImVec2 mark_dims = mark_src->CalcTextSizeA(mark_sz, FLT_MAX, 0.0f, "S");
                                    ldl->AddText(mark_src, mark_sz,
                                                 ImVec2((img_min.x + img_max.x - mark_dims.x) * 0.5f,
                                                        (img_min.y + img_max.y - mark_dims.y) * 0.5f),
                                                 IM_COL32(167, 120, 255, 110), "S");
                                }

                                // Badges over the thumbnail
                                float badge_x = img_min.x + 7.0f * scale;
                                const float badge_y = img_max.y - 24.0f * scale;
                                const ImU32 badge_bg = IM_COL32(10, 12, 16, 220);
                                if (item.verified)
                                    badge_x += browser_badge(ldl, ImVec2(badge_x, badge_y), "VERIFIED",
                                                             IM_COL32(126, 222, 152, 255), badge_bg, scale);
                                if (item.keyless)
                                    badge_x += browser_badge(ldl, ImVec2(badge_x, badge_y), "KEYLESS",
                                                             IM_COL32(130, 190, 255, 255), badge_bg, scale);
                                if (item.key)
                                    badge_x += browser_badge(ldl, ImVec2(badge_x, badge_y), "KEY",
                                                             IM_COL32(240, 190, 110, 255), badge_bg, scale);
                                if (item.patched)
                                    badge_x += browser_badge(ldl, ImVec2(badge_x, badge_y), "PATCHED",
                                                             IM_COL32(250, 120, 112, 255), badge_bg, scale);

                                // Title and game under the thumbnail
                                const float text_x = p.x + 12.0f * scale;
                                const float title_y = img_max.y + 8.0f * scale;
                                ldl->PushClipRect(ImVec2(text_x, title_y + 1.0f * scale),
                                                  ImVec2(e.x - 10.0f * scale, title_y + 18.0f * scale), true);
                                ldl->AddText(ImVec2(text_x, title_y), kTextPrimary, item.title.c_str());
                                ldl->PopClipRect();

                                std::string meta = item.game;
                                if (meta.empty())
                                    meta = item.author.empty() ? "" : "@" + item.author;
                                if (!meta.empty())
                                {
                                    ldl->PushClipRect(ImVec2(text_x, title_y + 17.0f * scale),
                                                      ImVec2(e.x - 10.0f * scale, title_y + 34.0f * scale), true);
                                    ldl->AddText(ImVec2(text_x, title_y + 17.0f * scale), kTextSecondary, meta.c_str());
                                    ldl->PopClipRect();
                                }

                                // Footer: views on the left, Open / Run on the right
                                const float footer_y = e.y - 30.0f * scale;
                                const std::string views_text = browser_count_label(item.views) + " views";
                                ldl->AddText(ImVec2(text_x, footer_y + 4.0f * scale), kTextMuted, views_text.c_str());

                                const float btn_h = 22.0f * scale;
                                const float btn_w = 50.0f * scale;
                                const float btn_y = footer_y + 1.0f * scale;
                                const float run_x = e.x - 10.0f * scale - btn_w;
                                const float open_x = run_x - 5.0f * scale - btn_w;

                                char open_id[32];
                                char run_id[32];
                                snprintf(open_id, sizeof(open_id), "##browser_open_%zu", i);
                                snprintf(run_id, sizeof(run_id), "##browser_run_%zu", i);

                                SetCursorScreenPos(ImVec2(open_x, btn_y));
                                if (browser_button(open_id, "Open", btn_w, btn_h, false))
                                {
                                    if (item.source.empty())
                                        queue_toast("Script browser", "Script source is empty");
                                    else
                                    {
                                        add_tab(browser_tab_name(item.title), item.source);
                                        active_view = 0;
                                    }
                                }

                                SetCursorScreenPos(ImVec2(run_x, btn_y));
                                if (browser_button(run_id, "Run", btn_w, btn_h, true))
                                {
                                    if (item.source.empty())
                                        queue_toast("Script browser", "Script source is empty");
                                    else
                                        execute_script(item.source);
                                }
                            }
                            row_y += tile_h + gap;
                        }

                        // Infinite scroll: fetch the next page when the list nears its end.
                        const bool can_load_more = next_page <= total_pages;
                        SetCursorScreenPos(ImVec2(grid_origin.x, row_y));
                        if (can_load_more)
                        {
                            const float lm_w = 120.0f * scale;
                            const float lm_h = 26.0f * scale;
                            const ImVec2 lm_p(grid_origin.x + (avail_w - lm_w) * 0.5f, row_y + 2.0f * scale);
                            if (loading)
                            {
                                const char* text = "Loading more...";
                                const ImVec2 ts = CalcTextSize(text);
                                ldl->AddText(ImVec2(lm_p.x + (lm_w - ts.x) * 0.5f, lm_p.y + (lm_h - ts.y) * 0.5f),
                                             kTextMuted, text);
                            }
                            else
                            {
                                SetCursorScreenPos(lm_p);
                                if (browser_button("##load_more", "Load more", lm_w, lm_h, false))
                                    browser_start_load_more();
                            }
                            row_y += lm_h + 12.0f * scale;
                        }
                        else
                        {
                            const char* end_text = "You've reached the end";
                            const ImVec2 ts = CalcTextSize(end_text);
                            ldl->AddText(ImVec2(grid_origin.x + (avail_w - ts.x) * 0.5f, row_y + 6.0f * scale),
                                         kTextMuted, end_text);
                            row_y += ts.y + 20.0f * scale;
                        }

                        SetCursorScreenPos(ImVec2(grid_origin.x, row_y));
                        Dummy(ImVec2(1.0f, 1.0f));

                        const float scroll_max = GetScrollMaxY();
                        if (!loading && can_load_more && scroll_max > 0.0f &&
                            GetScrollY() >= scroll_max - 80.0f * scale)
                            browser_start_load_more();
                    }
                }
                EndChild();
                PopStyleColor(3);
                PopStyleVar(2);
            }
        }
        EndChild();

        if (show_sidebar)
        {
            // Vertical hairline divider between main pane and right explorer
            dl->AddLine(ImVec2(origin.x + main_w, body_y), ImVec2(origin.x + main_w, origin.y + size.y), kBorder, 1.0f);

            // ── Right Explorer Sidebar (flat script list, no section headers) ──
            SetCursorScreenPos(ImVec2(origin.x + main_w + 1.0f, body_y));
            BeginChild("##explorer", ImVec2(sidebar_w - 1.0f, body_h), false, ImGuiWindowFlags_NoScrollbar);
            {
                ImDrawList* edl = GetWindowDrawList();
                const ImVec2 e_org = GetWindowPos();

                // Search bar (34px)
                draw_vec_icon(edl, vec_icon::search, ImVec2(e_org.x + 16.0f * scale, e_org.y + tabstrip_h * 0.5f),
                              12.0f * scale, kTextMuted);
                SetCursorScreenPos(ImVec2(e_org.x + 28.0f * scale, e_org.y + (tabstrip_h - 22.0f * scale) * 0.5f));
                PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
                PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
                PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
                SetNextItemWidth(sidebar_w - 36.0f * scale);
                InputTextWithHint("##exp_search", "Search scripts...", explorer_filter, sizeof(explorer_filter));
                PopStyleColor(3);

                edl->AddLine(ImVec2(e_org.x, e_org.y + tabstrip_h), ImVec2(e_org.x + sidebar_w, e_org.y + tabstrip_h),
                             kBorder, 1.0f);

                // Flat script list (UI sans-serif font + small Lua icon)
                SetCursorScreenPos(ImVec2(e_org.x, e_org.y + tabstrip_h + 1.0f));
                PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 0.0f));
                BeginChild("##exp_list", ImVec2(sidebar_w - 1.0f, body_h - tabstrip_h - 1.0f), false);
                {
                    ImDrawList* ldl = GetWindowDrawList();
                    const float row_h = 28.0f * scale;
                    const float logo_r = 5.0f * scale;
                    for (size_t i = 0; i < cached_scripts.size(); ++i)
                    {
                        const auto& item = cached_scripts[i];
                        if (!contains_icase(item.name, explorer_filter))
                            continue;

                        ImVec2 rp = GetCursorScreenPos();
                        char row_id[32];
                        snprintf(row_id, sizeof(row_id), "##exp_%zu", i);
                        const bool clicked = InvisibleButton(row_id, ImVec2(sidebar_w - 2.0f, row_h));
                        const bool hovered = IsItemHovered();

                        if (hovered)
                            ldl->AddRectFilled(rp, ImVec2(rp.x + sidebar_w - 2.0f, rp.y + row_h), kBgActive);

                        draw_lua_logo(ldl, ImVec2(rp.x + 14.0f * scale + logo_r, rp.y + row_h * 0.5f), logo_r,
                                      hovered ? kBlue : kTextMuted);
                        ldl->AddText(ImVec2(rp.x + 14.0f * scale + logo_r * 2.0f + 8.0f * scale,
                                            rp.y + (row_h - GetFontSize()) * 0.5f),
                                     hovered ? kTextPrimary : kTextSecondary, item.name.c_str());

                        if (clicked)
                        {
                            std::string content = item.source;
                            if (content.empty() && !item.disk_path.empty())
                            {
                                std::ifstream in(item.disk_path, std::ios::binary);
                                if (in)
                                {
                                    std::ostringstream ss;
                                    ss << in.rdbuf();
                                    content = ss.str();
                                }
                            }
                            add_tab(item.name, content);
                            active_view = 0;
                        }
                    }
                }
                EndChild();
                PopStyleVar();
            }
            EndChild();
        }
    }
    End();

    PopStyleColor(2);
    PopStyleVar();
}
