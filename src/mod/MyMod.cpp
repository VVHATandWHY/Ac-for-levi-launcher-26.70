#include "mod/MyMod.h"

#include <jni.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <random>
#include <string>
#include <string_view>
#include <thread>

#include <pl/Mod.hpp>
#include <pl/ModMenu.hpp>

namespace {

constexpr const char *kModule = "autoclicker.main";
constexpr const char *kButton = "autoclicker.toggle";

// Настройки (меняются из Mod Menu)
std::atomic<bool> gModule{true};   // модуль включён в меню
std::atomic<bool> gActive{false};  // кнопка AC на экране
std::atomic<bool> gLmb{true};
std::atomic<bool> gRmb{false};
std::atomic<bool> gRandom{false};
std::atomic<int> gCps{10};
std::atomic<int> gMinCps{8};
std::atomic<int> gMaxCps{12};

std::atomic<bool> gRunning{false};
std::thread gThread;

void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

bool failed(JNIEnv *env) {
    if (!env->ExceptionCheck()) return false;
    env->ExceptionDescribe();
    env->ExceptionClear();
    return true;
}

// Класс лаунчера, через который он сам шлёт клики мыши
jclass findControls(JNIEnv *env) {
    jclass at = env->FindClass("android/app/ActivityThread");
    if (failed(env)) return nullptr;
    jobject app = env->CallStaticObjectMethod(at,
        env->GetStaticMethodID(at, "currentApplication", "()Landroid/app/Application;"));
    if (failed(env) || !app) return nullptr;
    jclass ctx = env->FindClass("android/content/Context");
    jobject loader = env->CallObjectMethod(app,
        env->GetMethodID(ctx, "getClassLoader", "()Ljava/lang/ClassLoader;"));
    if (failed(env) || !loader) return nullptr;
    jclass cl = env->FindClass("java/lang/ClassLoader");
    jstring name = env->NewStringUTF(
        "org.levimc.launcher.core.mods.inbuilt.nativemod.PojavControlsMod");
    auto cls = static_cast<jclass>(env->CallObjectMethod(loader,
        env->GetMethodID(cl, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;"), name));
    if (failed(env) || !cls) return nullptr;
    return static_cast<jclass>(env->NewGlobalRef(cls));
}

void clickerLoop(JavaVM *vm) {
    JNIEnv *env = nullptr;
    if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return;

    std::mt19937 rng(std::random_device{}());
    jclass cls = nullptr;
    jmethodID setEnabled = nullptr, send = nullptr;

    while (gRunning) {
        if (!gModule || !gActive || (!gLmb && !gRmb)) {
            sleepMs(50);
            continue;
        }
        if (!cls) {
            cls = findControls(env);
            if (cls) {
                setEnabled = env->GetStaticMethodID(cls, "setEnabled", "(Z)Z");
                if (!failed(env)) send = env->GetStaticMethodID(cls, "nativeSendMouseButton", "(IZ)V");
                failed(env);
            }
            if (!send) {
                gActive = false;  // лаунчер не поддерживает этот способ
                cls = nullptr;
                continue;
            }
        }
        if (!env->CallStaticBooleanMethod(cls, setEnabled, JNI_TRUE) || failed(env)) {
            gActive = false;
            continue;
        }

        int cps = gCps;
        if (gRandom) {
            int a = gMinCps, b = gMaxCps;
            std::uniform_int_distribution<int> dist(std::min(a, b), std::max(a, b));
            cps = dist(rng);  // новое случайное значение перед каждым кликом
        }
        const int period = 1000 / std::max(1, cps);
        const bool left = gLmb, right = gRmb;

        // 1 = ЛКМ, 2 = ПКМ (MotionEvent.BUTTON_PRIMARY / SECONDARY)
        if (left) env->CallStaticVoidMethod(cls, send, 1, JNI_TRUE);
        if (right) env->CallStaticVoidMethod(cls, send, 2, JNI_TRUE);
        sleepMs(period / 2);
        if (left) env->CallStaticVoidMethod(cls, send, 1, JNI_FALSE);
        if (right) env->CallStaticVoidMethod(cls, send, 2, JNI_FALSE);
        failed(env);
        sleepMs(period - period / 2);
    }

    if (cls) env->DeleteGlobalRef(cls);
    vm->DetachCurrentThread();
}

void onConfig(std::string_view, std::string_view key, std::string_view value) {
    const std::string v(value);
    const bool on = v == "true" || v == "1";
    const int n = std::clamp(std::atoi(v.c_str()), 1, 20);
    if (key == "lmb") gLmb = on;
    else if (key == "rmb") gRmb = on;
    else if (key == "random") gRandom = on;
    else if (key == "cps") gCps = n;
    else if (key == "min") gMinCps = n;
    else if (key == "max") gMaxCps = n;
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
        .config("lmb", "ЛКМ (удар)", ConfigType::Toggle, "true")
        .config("rmb", "ПКМ (использовать)", ConfigType::Toggle, "false")
        .config("cps", "CPS", ConfigType::SliderInt, "10", "1", "20")
        .config("random", "Случайный CPS", ConfigType::Toggle, "false")
        .config("min", "Мин. CPS", ConfigType::SliderInt, "8", "1", "20")
        .config("max", "Макс. CPS", ConfigType::SliderInt, "12", "1", "20")
        .onToggle([](std::string_view, bool on) {
            gModule = on;
            if (!on) gActive = false;
        })
        .onConfigChanged(onConfig)
        .registerModule();

    const bool button = pl::modmenu::ButtonBuilder(kButton, "Автокликер вкл/выкл")
        .moduleId(kModule)
        .modId(std::string(getSelf().getId()))
        .label("AC")
        .behavior(pl::modmenu::ButtonBehavior::Toggle)
        .onEvent([](std::string_view, pl::modmenu::ButtonEvent event, float value) {
            if (event == pl::modmenu::ButtonEvent::StateChanged) gActive = value > 0.5f;
        })
        .registerButton();

    if (!menu || !button) return false;

    gRunning = true;
    gThread = std::thread(clickerLoop, getSelf().getJavaVM());
    return true;
}

bool ClangeMeMod::disable() {
    gActive = false;
    gRunning = false;
    if (gThread.joinable()) gThread.join();
    pl::modmenu::unregisterButton(kButton);
    pl::modmenu::unregisterModule(kModule);
    return true;
}

bool ClangeMeMod::unload() { return true; }

}  // namespace clange_me
