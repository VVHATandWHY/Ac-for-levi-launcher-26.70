#include "mod/MyMod.h"

#include <cstdio>
#include <android/log.h>
#include <dlfcn.h>
#include <jni.h>
#include <link.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <map>
#include <random>
#include <time.h>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <pl/Input.hpp>
#include <pl/Mod.hpp>
#include <pl/ModMenu.hpp>
#include <pl/memory/Hook.hpp>

// Тестовый этап 1: ЛКМ бьёт мобов вызовом функций игры, без событий мыши.
// Только Minecraft 26.70.03, arm64.
// Сигнатуры NormalTick и GameModeAttack и смещения GameMode взяты из
// github.com/Jeno081209/AutoAim (GPL-3.0); остальные из
// github.com/QYCottage/BedrockTools (MIT).

#define ACLOG(...) __android_log_print(ANDROID_LOG_INFO, "ACMOD", __VA_ARGS__)

namespace {

constexpr const char *kModule = "autoclicker.main";
constexpr const char *kButton = "autoclicker.lmb";

constexpr float kWidth = 1.8f;   // ширина кнопки (как было по умолчанию для "ЛКМ")
constexpr float kHeight = 1.0f;  // высота кнопки

// Меч в центре холста той же формы, что и кнопка, поэтому он не растягивается
std::string swordSvg(float width, float height) {
    const float side = std::min(width, height);
    const float boxW = 16.0f * width / side, boxH = 16.0f * height / side;
    char head[256];
    std::snprintf(head, sizeof(head),
                  "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"%d\" height=\"%d\" "
                  "viewBox=\"%.2f %.2f %.2f %.2f\">",
                  static_cast<int>(64 * width), static_cast<int>(64 * height),
                  (16.0f - boxW) / 2, (16.0f - boxH) / 2, boxW, boxH);
    return std::string(head) + R"SVG(
<path fill="#000000" fill-opacity="0.45" d="M12 2h3v3h-1v1h-1v1h-1v1h-1v1h-1v1h-1v2H8v-1H7v1H6v1H5v1H4v1H2v-2h1v-1h1v-1h1v-1H4V8h2V7h1V6h1V5h1V4h1V3h1V2z"/>
<path fill="#FFFFFF" d="M11 1h3v3h-1v1h-1v1h-1v1h-1v1H9v1H8v2H7V9H6v1H5v1H4v1H3v1H1v-2h1v-1h1V9h1V8H3V7h2V6h1V5h1V4h1V3h1V2h1V1z"/>
</svg>)SVG";
}

std::atomic<bool> gModule{true};
std::atomic<bool> gHeld{false};
std::atomic<bool> gLmb{true};
std::atomic<bool> gDry{false};    // только проверка, без удара
std::atomic<bool> gDoSwing{true};
std::atomic<const char *> gReason{"нет"};
std::atomic<bool> gHooked{false};
std::atomic<int> gTicks{0};
std::atomic<int> gFound{0};
std::atomic<int> gAttacks{0};
std::atomic<bool> gBroken{false};  // проверка не прошла: автоклик выключен
std::atomic<int> gMin{7};
std::atomic<int> gMax{9};
std::atomic<bool> gRunning{false};
std::atomic<bool> gReal{false};  // нажимать настоящую кнопку Minecraft
std::atomic<int> gRealClicks{0};
std::thread gClickThread;
std::atomic<bool> gJavaCd{false};  // бить только после отката оружия
std::atomic<int> gWeapon{1};       // 1 меч, 2 алмаз/незерит топор, 3 железный топор, 4 своя
std::atomic<int> gCustomMs{650};

// Пауза между ударами в режиме Java, с небольшим запасом и разбросом только вверх
int cooldownMs(std::mt19937 &rng) {
    const int w = gWeapon;
    const int base = w == 1 ? 650 : w == 2 ? 1050 : w == 3 ? 1160 : gCustomMs.load();
    return base + std::uniform_int_distribution<int>(0, 40)(rng);
}
std::atomic<int> gOpacity{-1};  // -1 = менять нечего
std::thread gThread;

bool failed(JNIEnv *env) {
    if (!env->ExceptionCheck()) return false;
    env->ExceptionDescribe();
    env->ExceptionClear();
    return true;
}

// Ищет класс лаунчера. Каждый шаг проверяется до следующего JNI-вызова.
jclass lookupClass(JNIEnv *env, const char *className) {
    jclass at = env->FindClass("android/app/ActivityThread");
    if (failed(env) || !at) return nullptr;
    jmethodID current = env->GetStaticMethodID(at, "currentApplication",
                                               "()Landroid/app/Application;");
    if (failed(env) || !current) return nullptr;
    jobject app = env->CallStaticObjectMethod(at, current);
    if (failed(env) || !app) return nullptr;

    jclass ctx = env->FindClass("android/content/Context");
    if (failed(env) || !ctx) return nullptr;
    jmethodID getLoader = env->GetMethodID(ctx, "getClassLoader", "()Ljava/lang/ClassLoader;");
    if (failed(env) || !getLoader) return nullptr;
    jobject loader = env->CallObjectMethod(app, getLoader);
    if (failed(env) || !loader) return nullptr;

    jclass cl = env->FindClass("java/lang/ClassLoader");
    if (failed(env) || !cl) return nullptr;
    jmethodID loadClass = env->GetMethodID(cl, "loadClass",
                                           "(Ljava/lang/String;)Ljava/lang/Class;");
    if (failed(env) || !loadClass) return nullptr;
    jstring name = env->NewStringUTF(className);
    if (failed(env) || !name) return nullptr;
    auto cls = static_cast<jclass>(env->CallObjectMethod(loader, loadClass, name));
    if (failed(env)) return nullptr;
    return cls;
}

// Пишет прозрачность кнопки в настройки лаунчера
void applyOpacity(JNIEnv *env, int percent) {
    if (env->PushLocalFrame(8) != JNI_OK) {
        failed(env);
        return;
    }
    [&] {
        jclass cls = lookupClass(env,
            "org.levimc.launcher.core.mods.inbuilt.manager.InbuiltModManager");
        jclass at = env->FindClass("android/app/ActivityThread");
        if (failed(env) || !cls || !at) return;
        jmethodID current = env->GetStaticMethodID(at, "currentApplication",
                                                   "()Landroid/app/Application;");
        if (failed(env) || !current) return;
        jobject app = env->CallStaticObjectMethod(at, current);
        if (failed(env) || !app) return;
        jmethodID get = env->GetStaticMethodID(cls, "getInstance",
            "(Landroid/content/Context;)Lorg/levimc/launcher/core/mods/inbuilt/manager/InbuiltModManager;");
        if (failed(env) || !get) return;
        jobject manager = env->CallStaticObjectMethod(cls, get, app);
        if (failed(env) || !manager) return;
        jmethodID set = env->GetMethodID(cls, "setOverlayOpacity", "(Ljava/lang/String;I)V");
        if (failed(env) || !set) return;
        {
            const std::string key = std::string("external_button:") + kButton;
            jstring name = env->NewStringUTF(key.c_str());
            if (failed(env) || !name) return;
            env->CallVoidMethod(manager, set, name, percent);
            if (failed(env)) return;
        }
    }();
    env->PopLocalFrame(nullptr);
}

// ---- функции игры ----
struct Vec3 { float x, y, z; };

using TickFn = void (*)(void *player);
using AttackFn = bool (*)(void *gameMode, void *target, bool sound, const Vec3 *hit);
using HitFn = void *(*)(void *level);
using EntityFn = void *(*)(void *hitResult);
// Функция читает w1 и w2, поэтому передаём все аргументы как есть
using SwingFn = bool (*)(void *player, std::uint64_t a1, std::uint64_t a2, std::uint64_t a3);

TickFn gTickOriginal = nullptr;
void *gTickTarget = nullptr;
AttackFn gAttack = nullptr;
HitFn gGetHit = nullptr;
EntityFn gGetEntity = nullptr;
SwingFn gSwingOriginal = nullptr;
void *gSwingTarget = nullptr;
std::atomic<bool> gSwingKnown{false};
std::atomic<std::uint64_t> gSwingA2{0}, gSwingA3{0};
std::atomic<int> gSwingLogs{0};

// Запоминает, с чем игра сама вызывает взмах при ручном ударе
bool swingDetour(void *player, std::uint64_t a1, std::uint64_t a2, std::uint64_t a3) {
    const bool result = gSwingOriginal(player, a1, a2, a3);
    if (gSwingLogs.fetch_add(1) < 40)
        ACLOG("взмах игры: a1=%u a2=%u a3=%u", static_cast<unsigned>(a1 & 0xFF),
              static_cast<unsigned>(a2), static_cast<unsigned>(a3));
    if ((a1 & 0xFF) == 4) {
        gSwingA2 = a2;
        gSwingA3 = a3;
        gSwingKnown = true;
    }
    return result;
}

// ---- проверки ----
std::uintptr_t gBase = 0;
std::uintptr_t gEnd = 0;
std::vector<std::pair<const std::uint8_t *, std::size_t>> gCode;
int gPipe[2] = {-1, -1};

// Читает память через ядро: на плохом адресе вернёт false, а не уронит игру
template <class T>
bool read(const void *base, std::size_t offset, T &out) {
    static_assert(sizeof(T) <= 64);
    // Старший байт указателя (метка) процессор игнорирует, а ядро может отвергнуть
    const auto address =
        (reinterpret_cast<std::uintptr_t>(base) & 0x00FFFFFFFFFFFFFFull) + offset;
    if (!base || write(gPipe[1], reinterpret_cast<const void *>(address), sizeof(T)) !=
                     static_cast<ssize_t>(sizeof(T)))
        return false;
    return ::read(gPipe[0], &out, sizeof(T)) == static_cast<ssize_t>(sizeof(T));
}

int moduleCallback(dl_phdr_info *info, std::size_t, void *) {
    if (!info->dlpi_name ||
        std::string_view(info->dlpi_name).find("libminecraftpe.so") == std::string_view::npos)
        return 0;
    gBase = info->dlpi_addr;
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const auto &ph = info->dlpi_phdr[i];
        if (ph.p_type != PT_LOAD) continue;
        const auto start = gBase + ph.p_vaddr;
        gEnd = std::max<std::uintptr_t>(gEnd, start + ph.p_memsz);
        if ((ph.p_flags & PF_X) && (ph.p_flags & PF_R))
            gCode.emplace_back(reinterpret_cast<const std::uint8_t *>(start), ph.p_memsz);
    }
    return 1;
}

// Адрес возвращается, только если совпадение в коде игры ровно одно
std::uintptr_t find(const char *name, std::string_view pattern) {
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
    std::uintptr_t found = 0;
    int count = 0;
    for (const auto &[code, size] : gCode) {
        for (std::size_t pos = 0; pos + bytes.size() <= size && count < 2; pos += 4) {
            std::size_t k = 0;
            while (k < bytes.size() && (bytes[k] < 0 || code[pos + k] == bytes[k])) ++k;
            if (k == bytes.size()) {
                found = reinterpret_cast<std::uintptr_t>(code + pos);
                ++count;
            }
        }
    }
    ACLOG("%s: совпадений %d, смещение 0x%zx", name, count,
          count ? static_cast<std::size_t>(found - gBase) : 0);
    return count == 1 ? found : 0;
}

void broken(const char *why) {
    gReason = why;
    if (!gBroken.exchange(true)) ACLOG("автоклик выключен: %s", why);
}

// Один удар. false = сейчас бить некого или проверка не прошла
bool hitOnce(void *player) {
    void *gameMode = nullptr, *owner = nullptr, *level = nullptr, *table = nullptr;
    if (!read(player, 0xA20, gameMode) || !read(gameMode, 0x8, owner) || owner != player) {
        broken("GameMode игрока не совпал");
        return false;
    }
    // Таблица GameMode или SurvivalMode в сборке 26.70
    if (!read(gameMode, 0, table)) return false;
    const auto offset = reinterpret_cast<std::uintptr_t>(table) - gBase;
    auto near = [offset](std::uintptr_t v) { return offset + 0x10 >= v && offset <= v + 0x10; };
    if (!near(0x13e1eca0) && !near(0x13e1edd0)) {
        ACLOG("таблица GameMode: 0x%zx", static_cast<std::size_t>(offset));
        broken("неизвестная версия GameMode");
        return false;
    }
    if (!read(player, 0x1F0, level) || !read(level, 0, table)) {
        broken("Level недоступен");
        return false;
    }
    void *hit = gGetHit(level);
    int type = -1;
    Vec3 point{};
    if (!read(hit, 24, type) || type != 1 || !read(hit, 44, point)) return false;
    void *target = gGetEntity(hit);
    if (!target || target == player || !read(target, 0, table)) return false;
    const auto address = reinterpret_cast<std::uintptr_t>(table);
    if (address < gBase || address >= gEnd) return false;  // это не объект игры
    ++gFound;
    if (gDry) return true;  // проверка: цель есть, но игру не трогаем
    gAttack(gameMode, target, true, &point);
    ++gAttacks;
    // Свои вызовы идут мимо хука. Пока не было ручного удара, не машем
    if (gDoSwing && gSwingKnown) gSwingOriginal(player, 4, gSwingA2, gSwingA3);
    return true;
}

// Игровой поток, 20 раз в секунду: без ожиданий, блокировок и JNI
void clickTick(void *player) {
    using Clock = std::chrono::steady_clock;
    static Clock::time_point next{};
    static std::mt19937 rng(std::random_device{}());
    ++gTicks;
    static Clock::time_point ready{};  // когда кончится откат
    if (gReal || gBroken || !gModule || !gLmb || !gHeld) {
        next = {};
        return;
    }
    const auto now = Clock::now();
    if (gJavaCd) {
        next = {};
        // Откат тратится только на настоящий удар и не сбрасывается отпусканием кнопки
        if (now >= ready && hitOnce(player))
            ready = now + std::chrono::milliseconds(cooldownMs(rng));
        return;
    }
    if (next == Clock::time_point{} || now - next > std::chrono::milliseconds(150)) next = now;
    for (int n = 0; n < 3 && next <= now; ++n) {
        const int a = gMin, b = gMax;
        std::uniform_int_distribution<int> cps(std::min(a, b), std::max(a, b));
        next += std::chrono::microseconds(1000000 / cps(rng));  // новая задержка на каждый клик
        hitOnce(player);
    }
}

void tickDetour(void *player) {
    gTickOriginal(player);
    if (player) clickTick(player);
}

void installHooks() {
    dl_iterate_phdr(moduleCallback, nullptr);
    if (gCode.empty() || pipe(gPipe) != 0) {
        broken("не удалось подготовить проверки");
        return;
    }
    const auto tick = find("NormalTick",
        "E8 0F 19 FC FD 7B 01 A9 FC 6F 02 A9 FA 67 03 A9 F8 5F 04 A9 F6 57 05 A9 F4 4F 06 A9 "
        "FD 43 00 91 FF C3 09 D1 54 D0 3B D5 F3 03 00 AA 88 16 40 F9");
    const auto attack = find("GameModeAttack",
        "FF 43 07 D1 FD 7B 18 A9 FC CB 00 F9 F8 5F 1A A9 F6 57 1B A9 F4 4F 1C A9 FD 03 06 91 "
        "58 D0 3B D5 F3 03 00 AA F4 03 03 AA 08 17 40 F9 F5 03 02 2A");
    const auto hit = find("LevelGetHitResult",
        "? ? ? F9 C0 03 5F D6 ? ? ? F9 ? ? ? ? ? ? ? A9 ? ? ? A9 ? ? ? A9 FD 03 00 91 ? ? ? F9 "
        "? ? ? F9 ? ? ? B4 ? ? ? A9 F3 03 00 AA F4 03 08 AA ? ? ? B4 ? ? ? 91 ? ? ? 52 ? ? ? ? "
        "? ? ? F9 ? ? ? F9 ? ? ? B4 ? ? ? F9 ? ? ? 39 ? ? ? F9 ? ? ? 36 ? ? ? A9 ? ? ? A9 ? ? ? "
        "A8 C0 03 5F D6 ? ? ? ? ? ? ? 91 C0 03 5F D6");
    const auto entity = find("HitResultGetEntity",
        "? ? ? D1 ? ? ? A9 ? ? ? F9 ? ? ? 91 53 D0 3B D5 E8 03 00 AA ? ? ? 91 ? ? ? F9 ? ? ? 91 "
        "? ? ? F8 ? ? ? ? ? ? ? 91 ? ? ? ? ? ? ? 36 ? ? ? 91 ? ? ? 52 ? ? ? ? ? ? ? ? E0 03 1F AA "
        "? ? ? F9 ? ? ? F8 1F 01 09 EB ? ? ? 54 ? ? ? A9 ? ? ? F9 ? ? ? 91 C0 03 5F D6 ? ? ? ? "
        "? ? ? 91 C0 03 5F D6 ? ? ? D1 ? ? ? A9");
    const auto swing = find("LocalPlayerSwing",
        "? ? ? D1 ? ? ? A9 ? ? ? F9 ? ? ? A9 ? ? ? A9 ? ? ? 91 57 D0 3B D5 F5 03 02 2A F6 03 01 2A "
        "? ? ? F9");
    // Не нашлось хоть что-то: ничего не трогаем
    if (!tick || !attack || !hit || !entity || !swing) {
        broken("не все сигнатуры найдены однозначно");
        return;
    }

    gAttack = reinterpret_cast<AttackFn>(attack);
    gGetHit = reinterpret_cast<HitFn>(hit);
    gGetEntity = reinterpret_cast<EntityFn>(entity);
    void *swingTarget = reinterpret_cast<void *>(swing);
    if (pl::memory::hook(swingTarget, reinterpret_cast<void *>(&swingDetour),
                         reinterpret_cast<void **>(&gSwingOriginal)) != 0) {
        broken("хук взмаха не установился");
        return;
    }
    gSwingTarget = swingTarget;
    void *target = reinterpret_cast<void *>(tick);
    if (pl::memory::hook(target, reinterpret_cast<void *>(&tickDetour),
                         reinterpret_cast<void **>(&gTickOriginal)) == 0) {
        gTickTarget = target;
        gHooked = true;
        ACLOG("хук установлен");
    } else {
        broken("хук не установился");
    }
}

// Проба Real Button: одно касание экрана в точке (X%, Y%)
std::atomic<bool> gTapRequest{false};
std::atomic<int> gTapX{25}, gTapY{32};

bool jniFailed(JNIEnv *env, const char *what) {
    if (!env->ExceptionCheck()) return false;
    jthrowable error = env->ExceptionOccurred();
    env->ExceptionClear();
    ACLOG("тест касания: ошибка на шаге %s", what);
    // Текст исключения Java, чтобы причина была видна по фильтру ACMOD
    jclass object = env->FindClass("java/lang/Object");
    auto text = static_cast<jstring>(env->CallObjectMethod(
        error, env->GetMethodID(object, "toString", "()Ljava/lang/String;")));
    if (!env->ExceptionCheck() && text) {
        if (const char *chars = env->GetStringUTFChars(text, nullptr)) {
            ACLOG("причина: %s", chars);
            env->ReleaseStringUTFChars(text, chars);
        }
    }
    env->ExceptionClear();
    return true;
}

// Android не даёт вбрасывать ввод в систему, поэтому касание передаётся прямо
// окну игры. Делать это можно только в главном потоке: туда шлём команды через pipe
JavaVM *gVm = nullptr;
int gTapPipe[2] = {-1, -1};
void *gLooper = nullptr;

// Пальцы пользователя на окне игры. Всё это работает только в главном потоке
struct Finger { float x, y; };
std::map<int, Finger> gFingers;
jlong gGestureStart = 0;
constexpr int kBotFinger = 9;  // номер пальца мода

jlong uptimeNow() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<jlong>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

void setupTapLooper();

// Только запоминает касания и никогда их не забирает
bool trackTouch(const pl::input::TouchEvent &e) {
    if (gRunning) setupTapLooper();  // здесь мы точно в главном потоке
    if (e.action == 0) {  // первый палец
        gFingers.clear();
        gGestureStart = uptimeNow();
    }
    if (e.action == 1 || e.action == 6) gFingers.erase(e.pointerId);
    else if (e.action == 3) gFingers.clear();
    else gFingers[e.pointerId] = {e.x, e.y};
    return false;
}

// action: 0 = нажать, 1 = отпустить
void dispatchTap(JNIEnv *env, int action, bool log) {
    if (env->PushLocalFrame(32) != 0) return;
    [env, action, log] {
        jclass managerClass = lookupClass(env,
            "org.levimc.launcher.core.mods.inbuilt.overlay.InbuiltOverlayManager");
        if (!managerClass) { ACLOG("тест касания: класс лаунчера не найден"); return; }
        jmethodID get = env->GetStaticMethodID(managerClass, "getInstance",
            "()Lorg/levimc/launcher/core/mods/inbuilt/overlay/InbuiltOverlayManager;");
        if (jniFailed(env, "getInstance")) return;
        jobject manager = env->CallStaticObjectMethod(managerClass, get);
        if (jniFailed(env, "менеджер") || !manager) return;
        jfieldID field = env->GetFieldID(managerClass, "activity", "Landroid/app/Activity;");
        if (jniFailed(env, "поле activity")) return;
        jobject activity = env->GetObjectField(manager, field);
        if (!activity) return;
        jclass activityClass = env->GetObjectClass(activity);
        jmethodID toGame = env->GetMethodID(activityClass, "dispatchTouchEventToGame",
                                            "(Landroid/view/MotionEvent;)Z");
        if (jniFailed(env, "метод игры")) return;

        // Размер окна игры
        jmethodID getWindow = env->GetMethodID(activityClass, "getWindow", "()Landroid/view/Window;");
        jobject window = env->CallObjectMethod(activity, getWindow);
        if (jniFailed(env, "окно") || !window) return;
        jobject decor = env->CallObjectMethod(window, env->GetMethodID(
            env->GetObjectClass(window), "getDecorView", "()Landroid/view/View;"));
        if (jniFailed(env, "вид окна") || !decor) return;
        jclass view = env->GetObjectClass(decor);
        const int width = env->CallIntMethod(decor, env->GetMethodID(view, "getWidth", "()I"));
        const int height = env->CallIntMethod(decor, env->GetMethodID(view, "getHeight", "()I"));
        const float x = width * gTapX / 100.0f, y = height * gTapY / 100.0f;

        jclass clock = env->FindClass("android/os/SystemClock");
        const jlong time = env->CallStaticLongMethod(clock,
            env->GetStaticMethodID(clock, "uptimeMillis", "()J"));
        static jlong downTime = 0;
        if (action == 0) downTime = time;
        jclass motion = env->FindClass("android/view/MotionEvent");
        // Пальцы пользователя идут первыми, палец мода последним
        std::vector<std::pair<int, Finger>> all(gFingers.begin(), gFingers.end());
        const int others = static_cast<int>(all.size());
        all.push_back({kBotFinger, {x, y}});
        // Если пальцы уже на экране: 5 = ещё один опустился, 6 = поднялся
        const jint code = others == 0 ? action : (action == 0 ? 5 : 6) | (others << 8);

        jclass propsClass = env->FindClass("android/view/MotionEvent$PointerProperties");
        jclass coordsClass = env->FindClass("android/view/MotionEvent$PointerCoords");
        jobjectArray allProps = env->NewObjectArray(others + 1, propsClass, nullptr);
        jobjectArray allCoords = env->NewObjectArray(others + 1, coordsClass, nullptr);
        jmethodID newProps = env->GetMethodID(propsClass, "<init>", "()V");
        jmethodID newCoords = env->GetMethodID(coordsClass, "<init>", "()V");
        jfieldID idField = env->GetFieldID(propsClass, "id", "I");
        jfieldID toolField = env->GetFieldID(propsClass, "toolType", "I");
        jfieldID xField = env->GetFieldID(coordsClass, "x", "F");
        jfieldID yField = env->GetFieldID(coordsClass, "y", "F");
        jfieldID pressureField = env->GetFieldID(coordsClass, "pressure", "F");
        jfieldID sizeField = env->GetFieldID(coordsClass, "size", "F");
        if (jniFailed(env, "палец")) return;
        for (int k = 0; k <= others; ++k) {
            jobject props = env->NewObject(propsClass, newProps);
            env->SetIntField(props, idField, all[k].first);
            env->SetIntField(props, toolField, 1);  // палец
            jobject coords = env->NewObject(coordsClass, newCoords);
            env->SetFloatField(coords, xField, all[k].second.x);
            env->SetFloatField(coords, yField, all[k].second.y);
            env->SetFloatField(coords, pressureField, 1.0f);
            env->SetFloatField(coords, sizeField, 1.0f);
            env->SetObjectArrayElement(allProps, k, props);
            env->SetObjectArrayElement(allCoords, k, coords);
            env->DeleteLocalRef(props);
            env->DeleteLocalRef(coords);
        }
        jobject event = env->CallStaticObjectMethod(motion,
            env->GetStaticMethodID(motion, "obtain",
                "(JJII[Landroid/view/MotionEvent$PointerProperties;"
                "[Landroid/view/MotionEvent$PointerCoords;IIFFIIII)Landroid/view/MotionEvent;"),
            others == 0 ? downTime : gGestureStart, time, code, others + 1, allProps, allCoords,
            0, 0, 1.0f, 1.0f, 0, 0, 0x1002, 0);
        if (jniFailed(env, "событие")) return;
        const jboolean taken = env->CallBooleanMethod(activity, toGame, event);
        if (jniFailed(env, "отправка")) return;
        env->CallVoidMethod(event, env->GetMethodID(motion, "recycle", "()V"));
        if (log) ACLOG("тест касания %s: пальцев=%d x=%d y=%d окно %dx%d принято=%d",
              action == 0 ? "нажатие" : "отпускание", others, static_cast<int>(x),
              static_cast<int>(y), width, height, static_cast<int>(taken));
    }();
    env->PopLocalFrame(nullptr);
}

bool gBotDown = false;  // палец мода сейчас прижат (только главный поток)

// Вызывается в главном потоке. 0/1 = тест, 2/3 = нажать и отпустить при автоклике
int onTapCommand(int fd, int, void *) {
    char command = 0;
    JNIEnv *env = nullptr;
    if (::read(fd, &command, 1) != 1 || !gVm ||
        gVm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) != JNI_OK)
        return 1;
    const bool down = command == 0 || command == 2;
    // Кнопку уже отпустили: запоздавшее нажатие пропускаем
    if (command == 2 && !(gReal && gModule && gLmb && gHeld)) return 1;
    if (down == gBotDown) return 1;  // без двойных нажатий и лишних отпусканий
    dispatchTap(env, down ? 0 : 1, command < 2);
    gBotDown = down;
    if (command == 2) ++gRealClicks;
    return 1;  // продолжать слушать
}

// Звать из главного потока (настройки меняются в нём)
void setupTapLooper() {
    if (gLooper) return;
    if (gettid() != getpid()) {
        ACLOG("тест касания: настройка пришла не из главного потока");
        return;
    }
    void *lib = dlopen("libandroid.so", RTLD_NOW);
    if (!lib) return;
    auto current = reinterpret_cast<void *(*)()>(dlsym(lib, "ALooper_forThread"));
    using Callback = int (*)(int, int, void *);
    auto add = reinterpret_cast<int (*)(void *, int, int, int, Callback, void *)>(
        dlsym(lib, "ALooper_addFd"));
    if (!current || !add || ::pipe(gTapPipe) != 0) return;
    void *looper = current();
    // -2 = ALOOPER_POLL_CALLBACK, 1 = ALOOPER_EVENT_INPUT
    if (looper && add(looper, gTapPipe[0], -2, 1, onTapCommand, nullptr) == 1) gLooper = looper;
    else ACLOG("тест касания: не удалось подключиться к главному потоку");
}

void sendTapCommand(char action) {
    if (gTapPipe[1] < 0 || ::write(gTapPipe[1], &action, 1) != 1)
        ACLOG("тест касания: команда не отправлена");
}

// Повторные нажатия настоящей кнопки с заданным CPS
void clickerLoop() {
    using Clock = std::chrono::steady_clock;
    std::mt19937 rng(std::random_device{}());
    Clock::time_point ready{};
    while (gRunning) {
        const bool cd = gJavaCd;
        if (!(gReal && gModule && gLmb && gHeld) || (cd && Clock::now() < ready)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }
        const int a = gMin, b = gMax;
        std::uniform_int_distribution<int> cps(std::min(a, b), std::max(a, b));
        const int period = cd ? cooldownMs(rng) : 1000 / cps(rng);
        const int held = std::min(40, period / 2);
        if (cd) ready = Clock::now() + std::chrono::milliseconds(period);
        sendTapCommand(2);
        std::this_thread::sleep_for(std::chrono::milliseconds(held));
        sendTapCommand(3);  // отпускаем всегда
        // В режиме Java паузу отсчитывает ready, поток не засыпает надолго
        if (!cd) std::this_thread::sleep_for(std::chrono::milliseconds(period - held));
    }
}

// Ждёт загрузки игры, ставит хук и применяет прозрачность
void workerLoop(JavaVM *vm) {
    JNIEnv *env = nullptr;
    if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK || !env) return;
    bool installed = false;
    int loops = 0, tapCountdown = 0;
    while (gRunning) {
        if (!installed) {
            if (void *game = dlopen("libminecraftpe.so", RTLD_NOW | RTLD_NOLOAD)) {
                dlclose(game);
                installHooks();
                installed = true;
            }
        }
        // Раз в 5 секунд: состояние видно, даже если панель открыли поздно
        if (++loops % 50 == 0)
            ACLOG("real: вкл=%d нажатий=%d", int(gReal), int(gRealClicks));
        if (loops % 50 == 0)
            ACLOG("статус: хук=%d тики=%d целей=%d ударов=%d проверка=%d причина=%s",
                  int(gHooked), int(gTicks), int(gFound), int(gAttacks), int(gDry),
                  gReason.load());
        if (gTapRequest.exchange(false)) tapCountdown = 50;  // 5 секунд
        if (tapCountdown > 0 && --tapCountdown == 0) {
            sendTapCommand(0);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            sendTapCommand(1);
        }
        if (const int percent = gOpacity.exchange(-1); percent >= 0) applyOpacity(env, percent);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    vm->DetachCurrentThread();
}

void onConfig(std::string_view, std::string_view key, std::string_view value) {
    const int n = std::atoi(std::string(value).c_str());
    if (key == "dry") gDry = value == "true" || value == "1";
    else if (key == "swing") gDoSwing = value == "true" || value == "1";
    else if (key == "lmb") gLmb = value == "true" || value == "1";
    else if (key == "realbtn") gReal = value == "true" || value == "1";
    else if (key == "tapx") gTapX = std::clamp(n, 0, 100);
    else if (key == "tapy") gTapY = std::clamp(n, 0, 100);
    else if (key == "taptest") {
        if (value == "true" || value == "1") {
            setupTapLooper();
            gSwingLogs = 0;  // чтобы увидеть, вызовет ли касание взмах
            gTapRequest = true;
        }
    }
    else if (key == "opacity") gOpacity = std::clamp(n, 0, 100);
    else if (key == "javacd") gJavaCd = value == "true" || value == "1";
    else if (key == "weapon") gWeapon = std::clamp(n, 1, 4);
    else if (key == "cdms") gCustomMs = std::clamp(n, 300, 2000);
    else if (key == "lmin") gMin = std::clamp(n, 1, 50);
    else if (key == "lmax") gMax = std::clamp(n, 1, 50);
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
    JavaVM *vm = getSelf().getJavaVM();
    const std::string modId(getSelf().getId());
    if (!vm) return false;
    if (!pl::modmenu::ModuleBuilder(kModule, "Better Tools")
             .description("modules for comfortable PvP.")
             .modId(modId)
             .defaultEnabled(true)
             .config("dry", "Только проверка (без удара)", ConfigType::Toggle, "false")
             .config("swing", "Взмах рукой", ConfigType::Toggle, "true")
             .config("lmb", "ЛКМ включена", ConfigType::Toggle, "true")
             .config("lmin", "ЛКМ: Min CPS", ConfigType::SliderInt, "7", "1", "50")
             .config("lmax", "ЛКМ: Max CPS", ConfigType::SliderInt, "9", "1", "50")
             .config("javacd", "Java cooldown (CPS не учитывается)", ConfigType::Toggle, "false")
             .config("weapon", "Оружие: 1 меч, 2 алм/незерит топор, 3 жел топор, 4 своя", ConfigType::SliderInt, "1", "1", "4")
             .config("cdms", "Своя задержка, мс", ConfigType::SliderInt, "650", "300", "2000")
             .config("opacity", "Прозрачность кнопки, %", ConfigType::SliderInt, "100", "0", "100")
             .config("realbtn", "Real Button (кнопка Minecraft)", ConfigType::Toggle, "false")
             .config("tapx", "Кнопка Minecraft: X, %", ConfigType::SliderInt, "25", "0", "100")
             .config("tapy", "Кнопка Minecraft: Y, %", ConfigType::SliderInt, "32", "0", "100")
             .config("taptest", "Тест касания (через 5 с)", ConfigType::Toggle, "false")
             .onToggle([](std::string_view, bool on) {
                 gModule = on;
                 if (!on) gHeld = false;
             })
             .onConfigChanged(onConfig)
             .registerModule())
        return false;

    const bool button = pl::modmenu::ButtonBuilder(kButton, "Автоклик ЛКМ")
        .moduleId(kModule)
        .modId(modId)
        .label("ЛКМ")
        // Цвета ARGB: тёмная полупрозрачная кнопка, светлее при нажатии
        .styleColors(0x80000000u, 0xB0808080u, 0xB0FFFFFFu)
        .sizeScale(kWidth, kHeight)
        .svgIcon(swordSvg(kWidth, kHeight))
        .behavior(pl::modmenu::ButtonBehavior::Hold)
        .onEvent([](std::string_view, pl::modmenu::ButtonEvent event, float) {
            if (event == pl::modmenu::ButtonEvent::Down) gHeld = true;
            else if (event == pl::modmenu::ButtonEvent::Up) gHeld = false;
        })
        .registerButton();
    if (!button) {
        pl::modmenu::unregisterModule(kModule);
        return false;
    }
    ACLOG("тестовая версия 14 включена");
    gRunning = true;
    gVm = vm;
    static bool tracking = false;  // подписку нельзя снять, поэтому один раз
    if (!tracking) {
        pl::input::registerTouchCallback(trackTouch);
        tracking = true;
    }
    gThread = std::thread(workerLoop, vm);
    gClickThread = std::thread(clickerLoop);
    return true;
}

bool ClangeMeMod::disable() {
    gRunning = false;
    gHeld = false;
    if (gThread.joinable()) gThread.join();
    if (gClickThread.joinable()) gClickThread.join();
    if (gBotDown && gVm) {  // не оставляем прижатый палец
        JNIEnv *env = nullptr;
        if (gettid() == getpid() &&
            gVm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) == JNI_OK)
            dispatchTap(env, 1, false);
        gBotDown = false;
    }
    if (gLooper) {
        if (void *lib = dlopen("libandroid.so", RTLD_NOW)) {
            auto remove = reinterpret_cast<int (*)(void *, int)>(dlsym(lib, "ALooper_removeFd"));
            if (remove) remove(gLooper, gTapPipe[0]);
        }
        ::close(gTapPipe[0]);
        ::close(gTapPipe[1]);
        gTapPipe[0] = gTapPipe[1] = -1;
        gLooper = nullptr;
    }
    if (gTickTarget) {
        pl::memory::unhook(gTickTarget, reinterpret_cast<void *>(&tickDetour));
        gTickTarget = nullptr;
    }
    if (gSwingTarget) {
        pl::memory::unhook(gSwingTarget, reinterpret_cast<void *>(&swingDetour));
        gSwingTarget = nullptr;
    }
    gSwingKnown = false;
    pl::modmenu::unregisterButton(kButton);
    pl::modmenu::unregisterModule(kModule);
    return true;
}

bool ClangeMeMod::unload() { return true; }

}  // namespace clange_me
