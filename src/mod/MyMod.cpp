#include "mod/MyMod.h"

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <android/log.h>
#include <dlfcn.h>
#include <link.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <pl/Input.hpp>
#include <pl/Mod.hpp>
#include <pl/ModMenu.hpp>
#include <pl/memory/Hook.hpp>

// Fast/Auto Loot. Кнопки рисуются самим модом поверх экрана сундука:
// кнопки Mod Menu лаунчер прячет на всех экранах, кроме игрового.
// Сигнатуры ContainerScreenController и смещения ItemStack взяты из
// github.com/QYCottage/BedrockTools (MIT); NormalTick — как в Better Tools.

#define LLOG(...) __android_log_print(ANDROID_LOG_INFO, "LOOT", __VA_ARGS__)

namespace {

constexpr const char *kModule = "betterloot.main";

// Кнопки: 0,1 — из сундука; 2,3 — в сундук; 4 — Fast Craft; 5 — «…»; 6 — «+»
constexpr int kButtons = 7;
enum Screen { NoScreen, Chest, Inventory, Table };
std::atomic<int> gKind{NoScreen};
std::atomic<bool> gShowCraft{true}, gKeep{false};
std::atomic<int> gMult{0};             // 0..4 обычные, 5..9 нестандартные, 10 своё число
std::atomic<int> gCustom{0};
std::atomic<bool> gFastLock{false};    // режим Fast: нажатие на кнопку включает и выключает
constexpr int kAll = 0x7FFFFFFF;
constexpr int kMults[] = {1, 16, 32, 64, kAll, 3, 6, 12, 24, 48};

int amountNow() {
    const int m = gMult;
    return m < 10 ? kMults[m] : std::max(1, gCustom.load());
}
enum Request { None = -1 };

std::atomic<bool> gModule{true};
std::atomic<bool> gRunning{false};
std::atomic<int> gRequest{None};
std::atomic<long long> gAsked{0};
std::atomic<bool> gShowFast{true}, gShowAuto{true};
std::atomic<int> gOpacity{100};
std::atomic<int> gScale{100};          // размер кнопок, %
std::atomic<int> gShiftX{0};           // сдвиг вправо/влево, % высоты экрана
std::atomic<bool> gChest{false};       // открыто окно сундука
std::atomic<int> gPressed{None};
std::atomic<int> gWidth{0}, gHeight{0};
std::thread gThread;

long long nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

void ask(int button) {
    gAsked = nowMs();
    gRequest = button;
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

int gPipe[2] = {-1, -1};

// Читает память через ядро: на плохом адресе вернёт false, а не уронит игру
bool readMem(std::uintptr_t address, void *out, std::size_t size) {
    address &= 0x00FFFFFFFFFFFFFFull;
    if (!address || write(gPipe[1], reinterpret_cast<const void *>(address), size) !=
                        static_cast<ssize_t>(size))
        return false;
    return ::read(gPipe[0], out, size) == static_cast<ssize_t>(size);
}

// Имя класса окна из RTTI. Пустая строка, если прочитать не удалось
std::string screenName(void *screen) {
    std::uintptr_t table = 0, type = 0, text = 0;
    std::string name;
    if (!readMem(reinterpret_cast<std::uintptr_t>(screen), &table, sizeof(table)) ||
        !readMem(table - 8, &type, sizeof(type)) || !readMem(type + 8, &text, sizeof(text)))
        return name;
    for (int i = 0; i < 96; ++i) {
        char c = 0;
        if (!readMem(text + i, &c, 1) || !c) break;
        name += c;
    }
    return name;
}

bool isChest(const std::string &name) {
    if (name.empty()) return true;  // имя неизвестно: лучше показать кнопки
    for (const char *part : {"Chest", "Barrel", "Shulker", "Container"})
        if (name.find(part) != std::string::npos) {
            // общий ContainerScreenController бывает и у других окон
            return name.find("Furnace") == std::string::npos;
        }
    return false;
}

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
    gRequest = None;
    const std::string name = screenName(a0);
    gChest = isChest(name);
    LLOG("окно открыто: %s, кнопки=%d", name.c_str(), int(gChest));
    return gOpenOriginal(a0, a1, a2, a3, a4, a5, a6, a7);
}

void *closeDetour(void *a0, void *a1, void *a2, void *a3, void *a4, void *a5, void *a6, void *a7) {
    {
        std::lock_guard lock(gLock);
        std::erase(gScreens, a0);
        if (gScreens.empty()) {
            gChest = false;
            gKind = NoScreen;
            gFastLock = false;
            // нестандартные множители всегда сбрасываются
            if (!gKeep || gMult > 4) gMult = 0;
        }
    }
    gRequest = None;
    return gCloseOriginal(a0, a1, a2, a3, a4, a5, a6, a7);
}

// Текущая работа. Всё это живёт только в игровом потоке
struct Job {
    void *screen = nullptr;
    bool fromChest = false;
    int passes = 0;
    int wait = 0;
} gJob;

// Переносит все непустые слоты за один раз
void moveAll() {
    // Сундуки, бочка и шалкер в интерфейсе игры называются одинаково
    const std::string source = gJob.fromChest ? "container_items" : "inventory_items";
    const int size = gJob.fromChest ? 54 : 27;  // хотбар как источник не трогаем
    int moved = 0;
    for (int i = 0; i < size; ++i) {
        const std::uint8_t *stack = gGetItem(gJob.screen, source, i);
        if (!stack || !stack[0x23] || !stack[0x22]) continue;  // пустой слот
        gAutoPlace(gJob.screen, kAll, source, i);
        ++moved;
    }
    LLOG("auto %s: отправлено стаков %d", source.c_str(), moved);
}

using SelectFn = std::uint32_t (*)(void *screen, const std::string &name, int index);
SelectFn gSelectOriginal = nullptr;

// Нажатие на слот. Пока активен Fast, этот стак сразу переносится
std::uint32_t selectDetour(void *screen, const std::string &name, int index) {
    const bool fast = gFastLock;
    if (fast && gModule && gShowFast && gKind == Chest && index >= 0 &&
        (name == "container_items" || name == "inventory_items" || name == "hotbar_items")) {
        LLOG("fast: %s %d", name.c_str(), index);
        gAutoPlace(screen, kAll, name, index);
        return 0;
    }
    return gSelectOriginal(screen, name, index);
}

void tickDetour(void *player) {
    gTickOriginal(player);
    // Только поток, который открывал окно: тик сервера сюда не пройдёт
    if (gettid() != gUiThread) return;
    void *screen = nullptr;
    {
        std::lock_guard lock(gLock);
        if (!gScreens.empty()) screen = gScreens.back();
    }
    const int request = gRequest.exchange(None);
    if (!screen || !gModule || gJob.screen != screen) gJob = {};
    if (!screen || !gModule) return;
    if (request != None && nowMs() - gAsked <= 500) {
        if (request == 4) {
            const std::string output = "crafting_output_items";
            const int amount = amountNow();
            LLOG("крафт: запрошено %d", amount);
            gJob = {};
            gAutoPlace(screen, amount, output, 0);
        } else {
            // второй проход подбирает то, что не ушло с первого раза
            gJob = {screen, request < 2, 2, 0};
        }
    }
    if (!gJob.screen || gJob.wait-- > 0) return;
    moveAll();
    if (--gJob.passes <= 0) gJob = {};
    else gJob.wait = 5;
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
    // Без этого хука не работает только Fast
    void *select = ok ? find("SlotSelected",
        "? ? ? A9 FD 03 00 91 ? ? ? F9 ? ? ? F9 00 01 3F D6 E0 03 1F 2A ? ? ? A8 C0 03 5F D6 "
        "? ? ? D1 ? ? ? A9") : nullptr;
    if (select && !addHook(select, reinterpret_cast<void *>(&selectDetour),
                           reinterpret_cast<void **>(&gSelectOriginal)))
        LLOG("fast: хук слотов не установился");
    LLOG(ok ? "хуки установлены" : "хуки не установились");
}

// ---- свои кнопки ----
using HudFn = unsigned char (*)(void *, void *);
HudFn gIsMenu = nullptr;  // «открыто меню» по данным лаунчера

bool visible(int button) {
    if (!gModule) return false;
    // Без открытого меню кнопок нет, даже если окно ещё не уничтожено.
    // Экран HUD остаётся «открытым» и под сундуком, поэтому по нему судить нельзя
    if (gIsMenu && !gIsMenu(nullptr, nullptr)) return false;
    const int kind = gKind;
    if (button < 4) return kind == Chest && (button % 2 ? gShowAuto : gShowFast);
    return gShowCraft && (kind == Inventory || kind == Table);
}

struct Box { float x, y, size; };

// Место кнопки в пикселях (начало сверху слева). Числа сняты со скриншотов 2340x1080:
// x — от центра экрана, всё в долях высоты
Box boxOf(int button) {
    struct Spot { float dx, y, size; };
    constexpr Spot chest[] = {{0.376f, 0.329f, 0.083f}, {0.376f, 0.426f, 0.083f},
                              {0.376f, 0.569f, 0.083f}, {0.376f, 0.666f, 0.083f}};
    constexpr Spot inventory[] = {{0.478f, 0.324f, 0.072f}, {0.340f, 0.435f, 0.064f},
                                  {0.408f, 0.435f, 0.064f}};
    constexpr Spot table[] = {{0.326f, 0.352f, 0.085f}, {0.213f, 0.481f, 0.054f},
                              {0.274f, 0.481f, 0.054f}};
    const Spot spot = button < 4 ? chest[button]
                      : gKind == Table ? table[button - 4] : inventory[button - 4];
    const float w = gWidth, h = gHeight;
    const float size = h * spot.size * gScale / 100.0f;
    const float cx = w / 2 + h * (spot.dx + gShiftX / 100.0f);
    return {cx - size / 2, h * spot.y - size / 2, size};
}

int gFinger = -1;  // палец, нажавший нашу кнопку (только главный поток)

bool onTouch(const pl::input::TouchEvent &e) {
    if (!gRunning) return false;
    if (e.action == 0) {
        gFinger = -1;
        gPressed = None;
        if (gOpacity < 0 || !gWidth) return false;
        for (int i = 0; i < kButtons; ++i) {
            const Box b = boxOf(i);
            if (visible(i) && e.x >= b.x && e.x <= b.x + b.size && e.y >= b.y &&
                e.y <= b.y + b.size) {
                gFinger = e.pointerId;
                gPressed = i;
                return true;  // игра это касание не получит
            }
        }
        return false;
    }
    if (gFinger < 0 || e.pointerId != gFinger) return false;
    if (e.action == 1 || e.action == 6) {
        const int button = gPressed.exchange(None);
        if (button == 0 || button == 2) {  // Fast: включить или выключить
            gFastLock = !gFastLock;
            LLOG("fast: %s", gFastLock ? "включён" : "выключен");
        } else if (button == 5) {  // x1 → x16 → x32 → x64 → всё
            gMult = gMult < 4 ? gMult + 1 : 0;
        } else if (button == 6) {  // 3 → 6 → 12 → 24 → 48 → своё
            const int m = gMult;
            const int last = gCustom > 0 ? 10 : 9;
            gMult = m >= 5 && m < last ? m + 1 : 5;
        } else if (button != None) {
            ask(button);
        }
        gFinger = -1;
    } else if (e.action == 3) {
        gPressed = None;
        gFinger = -1;
    }
    return true;
}

GLuint gProgram = 0, gVao = 0;
GLint gRectLoc = -1, gColorLoc = -1;

GLuint compile(GLenum type, const char *source) {
    const GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    return shader;
}

bool prepareGl() {
    if (gProgram) return true;
    const GLuint v = compile(GL_VERTEX_SHADER,
        "#version 300 es\nuniform vec4 r;\nvoid main(){vec2 p=vec2(float(gl_VertexID&1),"
        "float(gl_VertexID>>1));gl_Position=vec4(r.xy+p*r.zw,0.0,1.0);}");
    const GLuint f = compile(GL_FRAGMENT_SHADER,
        "#version 300 es\nprecision mediump float;uniform vec4 c;out vec4 o;void main(){o=c;}");
    const GLuint program = glCreateProgram();
    glAttachShader(program, v);
    glAttachShader(program, f);
    glLinkProgram(program);
    glDeleteShader(v);
    glDeleteShader(f);
    GLint ok = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok) {
        glDeleteProgram(program);
        return false;
    }
    gProgram = program;
    gRectLoc = glGetUniformLocation(program, "r");
    gColorLoc = glGetUniformLocation(program, "c");
    glGenVertexArrays(1, &gVao);
    return true;
}

// Прямоугольник в клетках сетки 20x20 внутри кнопки
void rect(const Box &b, float x, float y, float w, float h, std::uint32_t rgb) {
    const float u = b.size / 20.0f, sw = gWidth, sh = gHeight;
    const float left = b.x + x * u, top = b.y + y * u;
    glUniform4f(gRectLoc, left / sw * 2 - 1, 1 - (top + h * u) / sh * 2, w * u / sw * 2,
                h * u / sh * 2);
    glUniform4f(gColorLoc, ((rgb >> 16) & 255) / 255.0f, ((rgb >> 8) & 255) / 255.0f,
                (rgb & 255) / 255.0f, gOpacity / 100.0f);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

// Мелкий пиксельный шрифт 3x5: цифры, x, A, L
void text(const Box &b, const std::string &value) {
    static const char *const glyphs[] = {
        "111101101101111", "010110010010111", "111001111100111", "111001111001111",
        "101101111001001", "111100111001111", "111100111101111", "111001001001001",
        "111101111101111", "111101111001111", "000101010101000", "111101111101101",
        "100100100100111"};
    const std::string_view order = "0123456789xAL";
    const float cell = std::min(2.0f, 16.0f / (value.size() * 4 - 1));
    float x = 10.0f - cell * (value.size() * 4 - 1) / 2;
    for (char c : value) {
        const auto g = order.find(c);
        if (g != std::string_view::npos)
            for (int p = 0; p < 15; ++p)
                if (glyphs[g][p] == '1')
                    rect(b, x + (p % 3) * cell, 9.5f - cell * 2.5f + (p / 3) * cell, cell, cell,
                         0x262B36);
        x += cell * 4;
    }
}

void drawCraftIcon(const Box &b, int i) {
    if (i == 4) {  // стрелка вправо, на месте стрелки игры
        rect(b, 3, 8, 8, 4, 0x262B36);
        for (int col = 0; col < 6; ++col) rect(b, 11.0f + col, 4.0f + col, 1, 12.0f - col * 2, 0x262B36);
        return;
    }
    const int m = gMult;
    const bool mine = i == 5 ? m <= 4 : m > 4;  // на этой кнопке выбранный множитель
    if (mine) {
        const int amount = amountNow();
        text(b, amount == kAll ? std::string("ALL") : "x" + std::to_string(amount));
    } else if (i == 5) {
        for (float x : {4.0f, 9.0f, 14.0f}) rect(b, x, 11, 2, 2, 0x262B36);
    } else {
        rect(b, 9, 5, 2, 10, 0x262B36);
        rect(b, 5, 9, 10, 2, 0x262B36);
    }
}

// Какое окно крафта на экране: смотрим цвета нескольких точек готового кадра.
// Классы окон инвентаря и верстака по имени различить нельзя
int lookAtScreen(int w, int h) {
    GLint readFbo = 0, pack = 0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &readFbo);
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pack);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    auto is = [&](float dx, float y, int gray) {
        std::uint8_t c[4] = {};
        glReadPixels(static_cast<int>(w / 2 + h * dx), h - 1 - static_cast<int>(h * y), 1, 1,
                     GL_RGBA, GL_UNSIGNED_BYTE, c);
        for (int k = 0; k < 3; ++k)
            if (std::abs(c[k] - gray) > 6) return false;
        return true;
    };
    int kind = gChest ? Chest : NoScreen;
    // инвентарь: чёрное окно с персонажем и панель рядом с сеткой 2x2
    if (is(0.060f, 0.236f, 0) && is(0.218f, 0.465f, 0) && is(0.491f, 0.213f, 198))
        kind = Inventory;
    // верстак: сетка 3x3 и панель по сторонам от неё
    else if (is(0.093f, 0.284f, 139) && is(0.224f, 0.417f, 139) && is(0.537f, 0.222f, 198) &&
             is(0.019f, 0.306f, 198) && is(0.296f, 0.306f, 198))
        kind = Table;
    glBindBuffer(GL_PIXEL_PACK_BUFFER, pack);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, readFbo);
    return kind;
}

// Кнопка в стиле Minecraft: тёмный контур, светлый верх, тень снизу
void drawButton(int i) {
    const Box b = boxOf(i);
    const bool active = (i == 0 || i == 2) && gFastLock;
    const bool down = gPressed == i || active;
    rect(b, 1, 0, 18, 20, 0x1E2430);
    rect(b, 0, 1, 20, 18, 0x1E2430);
    rect(b, 1, 1, 18, 18, down ? 0x8B919C : 0xC6CAD2);  // светлая кромка
    rect(b, 2, 3, 17, 16, active ? 0x5FA04E : down ? 0x6F7682 : 0x8B919C);  // основной цвет
    rect(b, 1, 16, 18, 3, 0x555B68);                    // тень снизу

    if (i >= 4) {
        drawCraftIcon(b, i);
        return;
    }

    // Стрелка вверх (в сундук) или вниз (из сундука); две галочки = Auto
    const bool down_ = i < 2;
    auto part = [&](float x, float y, float w, float h) {
        rect(b, x, down_ ? 19 - y - h : y, w, h, 0x262B36);  // вниз = зеркально
    };
    if (i % 2 == 0) {
        for (int row = 0; row < 6; ++row) part(9.0f - row, 4.0f + row, 2.0f + row * 2, 1);
        part(8, 10, 4, 5);  // древко
    } else {
        for (float top : {4.0f, 10.0f})
            for (int row = 0; row < 5; ++row) {
                part(9.0f - row, top + row, 2, 1);
                part(9.0f + row, top + row, 2, 1);
            }
    }
}

using SwapFn = EGLBoolean (*)(EGLDisplay, EGLSurface);
SwapFn gSwapOriginal = nullptr;

void drawOverlay(EGLDisplay display, EGLSurface surface) {
    EGLint w = 0, h = 0;
    if (!eglQuerySurface(display, surface, EGL_WIDTH, &w) ||
        !eglQuerySurface(display, surface, EGL_HEIGHT, &h) || w <= 0 || h <= 0)
        return;
    gWidth = w;
    gHeight = h;
    bool open = false;
    {
        std::lock_guard lock(gLock);
        open = !gScreens.empty();
    }
    static int frame = 0;
    if (!open) gKind = NoScreen;
    else if (++frame % 10 == 0) gKind = lookAtScreen(w, h);
    if (open && frame % 120 == 0)
        LLOG("кадр: %dx%d окно=%d меню=%d", w, h, gKind.load(),
             gIsMenu ? int(gIsMenu(nullptr, nullptr)) : -1);
    bool any = false;
    for (int i = 0; i < kButtons; ++i) any = any || visible(i);
    if (gOpacity == 0 || !any) return;

    // Запоминаем состояние графики игры и потом возвращаем
    GLint program, vao, fbo, view[4], srcRgb, dstRgb, srcA, dstA, eqRgb, eqA;
    GLboolean mask[4];
    glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &fbo);
    glGetIntegerv(GL_VIEWPORT, view);
    glGetIntegerv(GL_BLEND_SRC_RGB, &srcRgb);
    glGetIntegerv(GL_BLEND_DST_RGB, &dstRgb);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &srcA);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &dstA);
    glGetIntegerv(GL_BLEND_EQUATION_RGB, &eqRgb);
    glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &eqA);
    glGetBooleanv(GL_COLOR_WRITEMASK, mask);
    const GLenum caps[] = {GL_BLEND, GL_DEPTH_TEST, GL_CULL_FACE, GL_SCISSOR_TEST, GL_STENCIL_TEST};
    GLboolean was[5];
    for (int i = 0; i < 5; ++i) was[i] = glIsEnabled(caps[i]);

    if (prepareGl()) {
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        glViewport(0, 0, w, h);
        glUseProgram(gProgram);
        glBindVertexArray(gVao);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_FALSE);
        glEnable(GL_BLEND);
        glBlendEquation(GL_FUNC_ADD);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        for (int i = 1; i < 5; ++i) glDisable(caps[i]);
        for (int i = 0; i < kButtons; ++i)
            if (visible(i)) drawButton(i);
    }

    for (int i = 0; i < 5; ++i) was[i] ? glEnable(caps[i]) : glDisable(caps[i]);
    glColorMask(mask[0], mask[1], mask[2], mask[3]);
    glBlendEquationSeparate(eqRgb, eqA);
    glBlendFuncSeparate(srcRgb, dstRgb, srcA, dstA);
    glViewport(view[0], view[1], view[2], view[3]);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
    glBindVertexArray(vao);
    glUseProgram(program);
}

EGLBoolean swapDetour(EGLDisplay display, EGLSurface surface) {
    if (gRunning && eglGetCurrentContext() != EGL_NO_CONTEXT) drawOverlay(display, surface);
    return gSwapOriginal(display, surface);
}

// Ставит хуки после загрузки игры
void workerLoop() {
    while (gRunning) {
        if (void *game = dlopen("libminecraftpe.so", RTLD_NOW | RTLD_NOLOAD)) {
            dlclose(game);
            if (void *pre = dlopen("libpreloader.so", RTLD_NOW | RTLD_NOLOAD))
                gIsMenu = reinterpret_cast<HudFn>(dlsym(
                    pre, "Java_org_levimc_launcher_preloader_PreloaderInput_nativeIsShowingMenu"));
            LLOG("проверка меню: %d", gIsMenu != nullptr);
            installHooks();
            if (!gHooks.empty()) {
                void *egl = dlopen("libEGL.so", RTLD_NOW);
                void *swap = egl ? dlsym(egl, "eglSwapBuffers") : nullptr;
                if (!swap || !addHook(swap, reinterpret_cast<void *>(&swapDetour),
                                      reinterpret_cast<void **>(&gSwapOriginal)))
                    LLOG("кнопки нарисовать нельзя: нет хука кадра");
                else
                    LLOG("хук кадра установлен");
            }
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

void onConfig(std::string_view, std::string_view key, std::string_view value) {
    const bool on = value == "true" || value == "1";
    const int n = std::atoi(std::string(value).c_str());
    if (key == "fast") gShowFast = on;
    else if (key == "auto") gShowAuto = on;
    else if (key == "craft") gShowCraft = on;
    else if (key == "keep") gKeep = on;
    else if (key == "custom") gCustom = std::clamp(n, 0, 64);
    else if (key == "opacity") gOpacity = std::clamp(n, 0, 100);
    else if (key == "scale") gScale = std::clamp(n, 50, 200);
    else if (key == "shiftx") gShiftX = std::clamp(n, -30, 30);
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
    using pl::modmenu::ConfigType;
    if (pipe(gPipe) != 0) return false;
    if (!pl::modmenu::ModuleBuilder(kModule, "Fast Loot & Fast Craft")
             .description("Fast and auto loot for chests.")
             .modId(std::string(getSelf().getId()))
             .defaultEnabled(true)
             .config("fast", "Fast Loot", ConfigType::Toggle, "true")
             .config("auto", "Auto Loot", ConfigType::Toggle, "true")
             .config("craft", "Fast Craft", ConfigType::Toggle, "true")
             .config("keep", "Сохранять множитель крафта", ConfigType::Toggle, "false")
             .config("custom", "Своё число для «+» (0 = нет)", ConfigType::SliderInt, "0", "0", "64")
             .config("opacity", "Прозрачность кнопок, %", ConfigType::SliderInt, "100", "0", "100")
             .config("scale", "Размер кнопок, %", ConfigType::SliderInt, "100", "50", "200")
             .config("shiftx", "Сдвиг кнопок по горизонтали", ConfigType::SliderInt, "0", "-30", "30")
             .onToggle([](std::string_view, bool on) { gModule = on; })
             .onConfigChanged(onConfig)
             .registerModule())
        return false;
    gRunning = true;
    static bool touch = false;  // подписку нельзя снять, поэтому один раз
    if (!touch) {
        pl::input::registerTouchCallback(onTouch);
        touch = true;
    }
    gThread = std::thread(workerLoop);
    return true;
}

bool ClangeMeMod::disable() {
    gRunning = false;
    if (gThread.joinable()) gThread.join();
    removeHooks();
    gChest = false;
    gKind = NoScreen;
    pl::modmenu::unregisterModule(kModule);
    ::close(gPipe[0]);
    ::close(gPipe[1]);
    return true;
}

bool ClangeMeMod::unload() { return true; }

}  // namespace clange_me
