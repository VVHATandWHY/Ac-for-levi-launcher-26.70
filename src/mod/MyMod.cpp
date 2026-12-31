#include "mod/MyMod.h"

#include <android/log.h>
#include <dlfcn.h>
#include <link.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <pl/Mod.hpp>
#include <pl/ModMenu.hpp>
#include <pl/memory/Hook.hpp>

// Этап 1: Fast Loot — один стак из инвентаря в открытый сундук.
// Сигнатуры ContainerScreenController и смещения ItemStack взяты из
// github.com/QYCottage/BedrockTools (MIT); NormalTick — как в Better Tools.

#define LLOG(...) __android_log_print(ANDROID_LOG_INFO, "LOOT", __VA_ARGS__)

namespace {

constexpr const char *kModule = "betterloot.main";
constexpr const char *kButton = "betterloot.fast";

std::atomic<bool> gModule{true};
std::atomic<bool> gRunning{false};
std::atomic<long long> gRequest{0};  // время нажатия, 0 = запроса нет
std::thread gThread;

long long nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

// ---- поиск функций игры ----
std::vector<std::pair<const std::uint8_t *, std::size_t>> gCode;

int moduleCallback(dl_phdr_info *info, std::size_t, void *) {
    if (!info->dlpi_name ||
        std::string_view(info->dlpi_name).find("libminecraftpe.so") == std::string_view::npos)
        return 0;
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const auto &ph = info->dlpi_phdr[i];
        if (ph.p_type == PT_LOAD && (ph.p_flags & PF_X) && (ph.p_flags & PF_R))
            gCode.emplace_back(
                reinterpret_cast<const std::uint8_t *>(info->dlpi_addr + ph.p_vaddr), ph.p_memsz);
    }
    return 1;
}

// Адрес возвращается, только если совпадение ровно одно
void *find(const char *name, std::string_view pattern) {
    std::vector<int> bytes;
    for (std::size_t i = 0; i < pattern.size(); ++i) {
        if (pattern[i] == ' ') continue;
        if (pattern[i] == '?') {
            bytes.push_back(-1);
        } else {
            bytes.push_back(std::stoi(std::string(pattern.substr(i, 2)), nullptr, 16));
            ++i;
        }
    }
    const std::uint8_t *found = nullptr;
    int count = 0;
    for (const auto &[code, size] : gCode) {
        for (std::size_t pos = 0; pos + bytes.size() <= size && count < 2; pos += 4) {
            std::size_t k = 0;
            while (k < bytes.size() && (bytes[k] < 0 || code[pos + k] == bytes[k])) ++k;
            if (k == bytes.size()) {
                found = code + pos;
                ++count;
            }
        }
    }
    LLOG("%s: совпадений %d", name, count);
    return count == 1 ? const_cast<std::uint8_t *>(found) : nullptr;
}

// ---- хуки ----
using AnyFn = void *(*)(void *, void *, void *, void *, void *, void *, void *, void *);
using TickFn = void (*)(void *player);
using GetItemFn = const std::uint8_t *(*)(void *controller, const std::string &name, int index);
using AutoPlaceFn = void (*)(void *controller, int amount, const std::string &name, int index);

AnyFn gOpenOriginal = nullptr;
AnyFn gCloseOriginal = nullptr;
TickFn gTickOriginal = nullptr;
GetItemFn gGetItem = nullptr;
AutoPlaceFn gAutoPlace = nullptr;
std::vector<std::pair<void *, void *>> gHooks;  // цель, замена

std::mutex gLock;
std::vector<void *> gScreens;  // открытые окна контейнеров
std::atomic<int> gUiThread{0};

void *openDetour(void *a0, void *a1, void *a2, void *a3, void *a4, void *a5, void *a6, void *a7) {
    {
        std::lock_guard lock(gLock);
        std::erase(gScreens, a0);
        gScreens.push_back(a0);
        gUiThread = gettid();
    }
    gRequest = 0;
    LLOG("окно открыто");
    return gOpenOriginal(a0, a1, a2, a3, a4, a5, a6, a7);
}

void *closeDetour(void *a0, void *a1, void *a2, void *a3, void *a4, void *a5, void *a6, void *a7) {
    {
        std::lock_guard lock(gLock);
        std::erase(gScreens, a0);
    }
    gRequest = 0;
    return gCloseOriginal(a0, a1, a2, a3, a4, a5, a6, a7);
}

// Переносит первый непустой стак основного инвентаря (хотбар не трогаем)
void moveOneStack(void *screen) {
    const std::string source = "inventory_items";
    for (int i = 0; i < 27; ++i) {
        const std::uint8_t *stack = gGetItem(screen, source, i);
        if (!stack || !stack[0x23] || !stack[0x22]) continue;  // пустой слот
        LLOG("переношу слот %d, количество %d", i, static_cast<int>(stack[0x22]));
        gAutoPlace(screen, 0x7FFFFFFF, source, i);
        return;
    }
    LLOG("в инвентаре нет предметов");
}

void tickDetour(void *player) {
    gTickOriginal(player);
    // Только поток, который открывал окно: тик сервера сюда не пройдёт
    if (gettid() != gUiThread) return;
    const long long asked = gRequest.exchange(0);
    if (!asked || !gModule || nowMs() - asked > 500) return;
    void *screen = nullptr;
    {
        std::lock_guard lock(gLock);
        if (!gScreens.empty()) screen = gScreens.back();
    }
    if (screen) moveOneStack(screen);
}

bool addHook(void *target, void *detour, void **original) {
    if (pl::memory::hook(target, detour, original) != 0) return false;
    gHooks.emplace_back(target, detour);
    return true;
}

void removeHooks() {
    for (auto &[target, detour] : gHooks) pl::memory::unhook(target, detour);
    gHooks.clear();
}

void installHooks() {
    gCode.clear();
    dl_iterate_phdr(moduleCallback, nullptr);
    void *tick = find("NormalTick",
        "E8 0F 19 FC FD 7B 01 A9 FC 6F 02 A9 FA 67 03 A9 F8 5F 04 A9 F6 57 05 A9 F4 4F 06 A9 "
        "FD 43 00 91 FF C3 09 D1 54 D0 3B D5 F3 03 00 AA 88 16 40 F9");
    void *open = find("ContainerOpen",
        "? ? ? A9 ? ? ? F9 FD 03 00 91 F3 03 00 AA ? ? ? ? ? ? ? F9 E1 03 1F 2A ? ? ? ? ? ? ? F9 "
        "? ? ? F9");
    void *close = find("ContainerDtor",
        "? ? ? D1 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? 91 56 D0 3B D5 F3 03 00 AA "
        "? ? ? F9 ? ? ? F9 ? ? ? ? ? ? ? 91 ? ? ? 39");
    void *getItem = find("GetItemStack",
        "? ? ? D1 ? ? ? A9 ? ? ? A9 ? ? ? 91 54 D0 3B D5 F3 03 00 AA ? ? ? 91 ? ? ? F9 ? ? ? F8 "
        "? ? ? ? ? ? ? F9 ? ? ? F9 ? ? ? 91 ? ? ? 91");
    void *autoPlace = find("HandleAutoPlace",
        "? ? ? D1 ? ? ? A9 ? ? ? F9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? 91 58 D0 3B D5 "
        "F3 03 03 2A");
    if (!tick || !open || !close || !getItem || !autoPlace) {
        LLOG("не все функции найдены, мод ничего не меняет");
        return;
    }
    gGetItem = reinterpret_cast<GetItemFn>(getItem);
    gAutoPlace = reinterpret_cast<AutoPlaceFn>(autoPlace);
    const bool ok =
        addHook(close, reinterpret_cast<void *>(&closeDetour), reinterpret_cast<void **>(&gCloseOriginal)) &&
        addHook(open, reinterpret_cast<void *>(&openDetour), reinterpret_cast<void **>(&gOpenOriginal)) &&
        addHook(tick, reinterpret_cast<void *>(&tickDetour), reinterpret_cast<void **>(&gTickOriginal));
    if (!ok) removeHooks();
    LLOG(ok ? "хуки установлены" : "хуки не установились");
}

// Ждёт загрузки игры и ставит хуки
void workerLoop() {
    while (gRunning) {
        if (void *game = dlopen("libminecraftpe.so", RTLD_NOW | RTLD_NOLOAD)) {
            dlclose(game);
            installHooks();
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

}  // namespace

namespace clange_me {

ClangeMeMod &ClangeMeMod::instance() {
    static ClangeMeMod mod;
    return mod;
}

ClangeMeMod::ClangeMeMod() : mSelf(*ll::mod::NativeMod::current()) {}

bool ClangeMeMod::load() { return true; }

bool ClangeMeMod::enable() {
    const std::string modId(getSelf().getId());
    if (!pl::modmenu::ModuleBuilder(kModule, "Fast Loot & Fast Craft")
             .description("Fast Loot: one stack into the open chest.")
             .modId(modId)
             .defaultEnabled(true)
             .onToggle([](std::string_view, bool on) { gModule = on; })
             .registerModule())
        return false;
    const bool button = pl::modmenu::ButtonBuilder(kButton, "Fast Loot")
        .moduleId(kModule)
        .modId(modId)
        .label("Fast")
        .styleColors(0x80000000u, 0xB0808080u, 0xB0FFFFFFu)
        .behavior(pl::modmenu::ButtonBehavior::Click)
        .onEvent([](std::string_view, pl::modmenu::ButtonEvent event, float) {
            if (event == pl::modmenu::ButtonEvent::Click) gRequest = nowMs();
        })
        .registerButton();
    if (!button) {
        pl::modmenu::unregisterModule(kModule);
        return false;
    }
    gRunning = true;
    gThread = std::thread(workerLoop);
    return true;
}

bool ClangeMeMod::disable() {
    gRunning = false;
    if (gThread.joinable()) gThread.join();
    removeHooks();
    pl::modmenu::unregisterButton(kButton);
    pl::modmenu::unregisterModule(kModule);
    return true;
}

bool ClangeMeMod::unload() { return true; }

}  // namespace clange_me
