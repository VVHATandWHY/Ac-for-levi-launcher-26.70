#include "mod/MyMod.h"

#include <jni.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <future>
#include <random>
#include <string>
#include <string_view>
#include <thread>

#include <pl/Mod.hpp>
#include <pl/ModMenu.hpp>

namespace {

constexpr const char *kModule = "autoclicker.main";

// Отдельные настройки и состояние для каждой кнопки мыши
struct Clicker {
    const char *buttonId;
    int mouse;  // 1 = ЛКМ, 2 = ПКМ
    std::atomic<bool> enabled{true};
    std::atomic<bool> held{false};
    std::atomic<int> minCps{8};
    std::atomic<int> maxCps{12};
};

Clicker gLeft{"autoclicker.lmb", 1};
Clicker gRight{"autoclicker.rmb", 2};

std::atomic<bool> gModule{true};
std::atomic<bool> gRunning{false};
// По умолчанию не кликаем при включённом Pojav: нажатие игрока не различить с нашим
std::atomic<bool> gWithPojav{false};
std::thread gThread;

void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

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

// Возвращает глобальную ссылку; все локальные освобождает PopLocalFrame
jclass findClass(JNIEnv *env, const char *className) {
    if (env->PushLocalFrame(16) != JNI_OK) {
        failed(env);
        return nullptr;
    }
    jclass local = lookupClass(env, className);
    jclass global = local ? static_cast<jclass>(env->NewGlobalRef(local)) : nullptr;
    if (failed(env)) global = nullptr;
    env->PopLocalFrame(nullptr);
    return global;
}

// Вызовы лаунчера. PojavControlsMod шлёт клики, PojavControls говорит,
// включил ли игрок «управление Pojav» (тогда его состояние не трогаем).
struct Launcher {
    JNIEnv *env;
    jclass mod = nullptr, pojav = nullptr;
    jmethodID setEnabledId = nullptr, sendId = nullptr, isEnabledId = nullptr;
    bool ready = false;

    jmethodID method(jclass cls, const char *name, const char *sig) {
        jmethodID id = env->GetStaticMethodID(cls, name, sig);
        return failed(env) ? nullptr : id;
    }

    bool resolve() {
        if (ready) return true;
        if (!mod) mod = findClass(env,
            "org.levimc.launcher.core.mods.inbuilt.nativemod.PojavControlsMod");
        if (!pojav) pojav = findClass(env, "org.levimc.pojavcontrols.PojavControls");
        if (!mod || !pojav) return false;
        setEnabledId = method(mod, "setEnabled", "(Z)Z");
        if (!setEnabledId) return false;
        sendId = method(mod, "nativeSendMouseButton", "(IZ)V");
        if (!sendId) return false;
        isEnabledId = method(pojav, "isEnabled", "()Z");
        ready = isEnabledId != nullptr;
        return ready;
    }

    bool setEnabled(bool value) {
        const jboolean ok = env->CallStaticBooleanMethod(mod, setEnabledId,
                                                         value ? JNI_TRUE : JNI_FALSE);
        const bool error = failed(env);
        return !error && ok;
    }

    bool playerUsesPojav() {  // при ошибке считаем, что да: чужое не выключаем
        const jboolean on = env->CallStaticBooleanMethod(pojav, isEnabledId);
        const bool error = failed(env);
        return error || on;
    }

    bool send(int button, bool down) {
        env->CallStaticVoidMethod(mod, sendId, button, down ? JNI_TRUE : JNI_FALSE);
        return !failed(env);
    }

    void release() {
        if (mod) env->DeleteGlobalRef(mod);
        if (pojav) env->DeleteGlobalRef(pojav);
    }
};

using Clock = std::chrono::steady_clock;

struct State {
    bool down = false;
    bool releasing = false;     // отпускание не прошло или нужно сейчас
    int failures = 0;
    Clock::time_point next{};
    int gapUs = 0;
};

void clickerLoop(JavaVM *vm, std::promise<bool> started) {
    JNIEnv *env = nullptr;
    if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK || !env) {
        started.set_value(false);
        return;
    }
    started.set_value(true);

    std::mt19937 rng(std::random_device{}());
    Launcher launcher{env};
    Clicker *clickers[2] = {&gLeft, &gRight};
    State states[2];
    bool armed = false;  // ввод включили мы, значит нам и выключать

    // Только для ввода, который включаем мы. При Pojav общее состояние не трогаем.
    auto reset = [&] {
        if (launcher.playerUsesPojav()) return false;
        if (!launcher.setEnabled(false)) return false;
        for (State &st : states) st = State{};
        armed = false;
        return true;
    };

    while (gRunning) {
        bool busy = false;
        for (int i = 0; i < 2; ++i) {
            Clicker &c = *clickers[i];
            State &st = states[i];
            const bool want = gModule && c.enabled && c.held;
            const auto now = Clock::now();

            if (st.releasing || (!want && st.down)) {
                busy = true;
                st.releasing = true;
                if (now < st.next) continue;
                if (launcher.send(c.mouse, false)) st = State{};
                else if (++st.failures < 3 || !reset())
                    st.next = now + std::chrono::milliseconds(20);
                continue;
            }
            if (!want) {
                st = State{};
                continue;
            }
            busy = true;

            if (!launcher.resolve()) {
                c.held = false;
                continue;
            }
            if (now < st.next) continue;

            if (!st.down) {
                const bool pojav = launcher.playerUsesPojav();
                if (pojav && !gWithPojav) {  // ждём, кнопку игрока не трогаем
                    st.next = now + std::chrono::milliseconds(100);
                    continue;
                }
                if (!pojav) {
                    if (!launcher.setEnabled(true)) {
                        c.held = false;
                        continue;
                    }
                    armed = true;
                }
                const int a = c.minCps, b = c.maxCps;
                std::uniform_int_distribution<int> dist(std::min(a, b), std::max(a, b));
                const int periodUs = 1000000 / dist(rng);  // новый CPS на каждый клик
                const bool late = st.next == Clock::time_point{} ||
                                  now - st.next > std::chrono::milliseconds(20);
                const auto start = late ? now : st.next;
                st.down = true;
                if (!launcher.send(c.mouse, true)) {  // неизвестно, нажалась ли
                    c.held = false;
                    st.releasing = true;
                    st.next = Clock::time_point{};
                    continue;
                }
                st.next = start + std::chrono::microseconds(periodUs / 2);
                st.gapUs = periodUs - periodUs / 2;
            } else {
                if (!launcher.send(c.mouse, false)) {
                    c.held = false;
                    st.releasing = true;
                    st.next = now + std::chrono::milliseconds(20);
                    continue;
                }
                st.down = false;
                st.next += std::chrono::microseconds(st.gapUs);
            }
        }
        // Обе кнопки свободны: возвращаем лаунчер в исходное состояние
        if (!busy && armed) {
            if (launcher.playerUsesPojav()) armed = false;
            else if (launcher.setEnabled(false)) armed = false;
        }
        sleepMs(busy ? 1 : 20);
    }

    // Выход: отпускаем, а если не выходит, сбрасываем весь ввод
    for (int n = 0; n < 20 && (states[0].down || states[1].down); ++n) {
        for (int i = 0; i < 2; ++i)
            if (states[i].down && launcher.send(clickers[i]->mouse, false)) states[i] = State{};
        if ((states[0].down || states[1].down) && !reset()) sleepMs(20);
    }
    if (armed && !launcher.playerUsesPojav()) launcher.setEnabled(false);
    launcher.release();
    vm->DetachCurrentThread();
}

// false, если поток не создался или не подключился к Java
bool startThread(JavaVM *vm) {
    if (!vm) return false;
    try {
        std::promise<bool> started;
        std::future<bool> result = started.get_future();
        gRunning = true;
        gThread = std::thread(clickerLoop, vm, std::move(started));
        if (result.get()) return true;
    } catch (const std::exception &) {
    }
    gRunning = false;
    if (gThread.joinable()) gThread.join();
    return false;
}

void unregisterAll() {
    pl::modmenu::unregisterButton(gRight.buttonId);
    pl::modmenu::unregisterButton(gLeft.buttonId);
    pl::modmenu::unregisterModule(kModule);
}

void onConfig(std::string_view, std::string_view key, std::string_view value) {
    const std::string v(value);
    const bool on = v == "true" || v == "1";
    const int n = std::clamp(std::atoi(v.c_str()), 1, 50);
    if (key == "lmb") gLeft.enabled = on;
    else if (key == "rmb") gRight.enabled = on;
    else if (key == "pojav") gWithPojav = on;
    else if (key == "lmin") gLeft.minCps = n;
    else if (key == "lmax") gLeft.maxCps = n;
    else if (key == "rmin") gRight.minCps = n;
    else if (key == "rmax") gRight.maxCps = n;
}

bool addHoldButton(Clicker &c, const char *label, const std::string &modId) {
    Clicker *p = &c;
    return pl::modmenu::ButtonBuilder(c.buttonId, std::string("Автоклик ") + label)
        .moduleId(kModule)
        .modId(modId)
        .label(label)
        .behavior(pl::modmenu::ButtonBehavior::Hold)
        .onEvent([p](std::string_view, pl::modmenu::ButtonEvent event, float) {
            if (event == pl::modmenu::ButtonEvent::Down) p->held = true;
            else if (event == pl::modmenu::ButtonEvent::Up) p->held = false;
        })
        .registerButton();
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
    const bool menu = pl::modmenu::ModuleBuilder(kModule, "Автокликер")
        .description("Автоклик ЛКМ/ПКМ для фермы мобов")
        .modId(std::string(getSelf().getId()))
        .defaultEnabled(true)
        .config("pojav", "Работать при включённом Pojav", ConfigType::Toggle, "false")
        .config("lmb", "ЛКМ включена", ConfigType::Toggle, "true")
        .config("lmin", "ЛКМ: Min CPS", ConfigType::SliderInt, "8", "1", "50")
        .config("lmax", "ЛКМ: Max CPS", ConfigType::SliderInt, "12", "1", "50")
        .config("rmb", "ПКМ включена", ConfigType::Toggle, "true")
        .config("rmin", "ПКМ: Min CPS", ConfigType::SliderInt, "8", "1", "50")
        .config("rmax", "ПКМ: Max CPS", ConfigType::SliderInt, "12", "1", "50")
        .onToggle([](std::string_view, bool on) {
            gModule = on;
            if (!on) {
                gLeft.held = false;
                gRight.held = false;
            }
        })
        .onConfigChanged(onConfig)
        .registerModule();

    const std::string modId(getSelf().getId());
    const bool left = menu && addHoldButton(gLeft, "ЛКМ", modId);
    const bool right = left && addHoldButton(gRight, "ПКМ", modId);

    if (!menu || !left || !right) {  // откатываем то, что успело зарегистрироваться
        if (right) pl::modmenu::unregisterButton(gRight.buttonId);
        if (left) pl::modmenu::unregisterButton(gLeft.buttonId);
        if (menu) pl::modmenu::unregisterModule(kModule);
        return false;
    }

    if (!startThread(getSelf().getJavaVM())) {
        unregisterAll();
        return false;
    }
    return true;
}

bool ClangeMeMod::disable() {
    gRunning = false;
    if (gThread.joinable()) gThread.join();
    unregisterAll();
    return true;
}

bool ClangeMeMod::unload() { return true; }

}  // namespace clange_me
