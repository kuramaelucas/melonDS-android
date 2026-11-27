#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <jni.h>
#include <map>
#include <string>
#include <vector>
#include <sstream>
#include <stdlib.h>
#include <pthread.h>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <unistd.h>
#include <cstdlib>
#include <time.h>
#include <MelonDS.h>
#include <MelonDSAudio.h>
#include <RomGbaSlotConfig.h>
#include <android/asset_manager_jni.h>
#include "UriFileHandler.h"
#include "JniEnvHandler.h"
#include "AndroidMelonEventMessenger.h"
#include "MelonDSAndroidInterface.h"
#include "MelonDSAndroidConfiguration.h"
#include "MelonDSAndroidCameraHandler.h"
#include "RetroAchievementsMapper.h"
#include "performancehint/ThreadSafePerformanceHintSession.h"
#include "performancehint/PerformanceHintManagerFactory.h"

#include "Platform.h"
#include "net/LAN.h"
#include "net/MPInterface.h"

enum GbaSlotType {
    NONE = 0,
    GBA_ROM = 1,
    RUMBLE_PAK = 2,
    MEMORY_EXPANSION = 3,
    MOTION_PAK_HOMEBREW = 4,
    MOTION_PAK_RETAIL = 5,
};

void* emulate(void*);
MelonDSAndroid::RomGbaSlotConfig* buildGbaSlotConfig(GbaSlotType slotType, const char* romPath, const char* savePath);

pthread_t emuThread;
pthread_mutex_t emuThreadMutex;
pthread_cond_t emuThreadCond;

bool started = false;

// Guards the current MPInterface instance. MPInterface::Set() destroys the previous instance, so
// anything that uses the interface (the emulator thread while running a frame, the background
// pump, session setup/teardown and the status queries made by the UI) must hold this lock.
// Lock order: when both are needed, multiplayerMutex must never be acquired while holding this one.
std::mutex multiplayerInterfaceMutex;

// While no game is running, a background thread keeps the multiplayer session alive (accepting
// connections, advertising the session and receiving player updates). While a game is running,
// the emulator thread takes over and the pump stays idle.
std::mutex multiplayerMutex;
std::condition_variable multiplayerPumpCondition;
std::thread multiplayerPumpThread;
bool multiplayerPumpRunning = false;
bool multiplayerPumpActive = false;

bool paused;

// The pump must service the session whenever the emulator thread isn't running frames: when no game is
// running, but also while the game is paused (in-game menu, settings opened from the game, app in the
// background). Otherwise nobody answers the other players and the connection times out.
static void setMultiplayerPumpActive(bool active)
{
    std::lock_guard<std::mutex> lock(multiplayerMutex);
    multiplayerPumpActive = active;
    multiplayerPumpCondition.notify_all();
}

static void startMultiplayerPump()
{
    std::lock_guard<std::mutex> lock(multiplayerMutex);
    multiplayerPumpActive = !started || paused;

    multiplayerPumpCondition.notify_all();
    if (multiplayerPumpRunning)
        return;

    multiplayerPumpRunning = true;
    multiplayerPumpThread = std::thread([]() {
        std::unique_lock<std::mutex> innerLock(multiplayerMutex);
        while (multiplayerPumpRunning)
        {
            if (!multiplayerPumpActive)
            {
                // Sleep until needed instead of periodically waking up the CPU during the whole game
                multiplayerPumpCondition.wait(innerLock, []() { return multiplayerPumpActive || !multiplayerPumpRunning; });
                continue;
            }

            // Release the pump state lock before taking the interface lock to respect the lock order
            innerLock.unlock();
            {
                std::lock_guard<std::mutex> interfaceLock(multiplayerInterfaceMutex);
                if (melonDS::MPInterface::GetType() == melonDS::MPInterface_LAN)
                    melonDS::MPInterface::Get().Process();
            }
            usleep(8000);
            innerLock.lock();
        }
    });
}

static void stopMultiplayerPump()
{
    {
        std::lock_guard<std::mutex> lock(multiplayerMutex);
        if (!multiplayerPumpRunning)
            return;
        multiplayerPumpRunning = false;
        multiplayerPumpCondition.notify_all();
    }
    multiplayerPumpThread.join();
}
bool stop;
std::atomic_bool isThreadReallyPaused = false;
int observedFrames = 0;
float fps = 0;
// Written by the UI thread and read by the emulator thread
std::atomic<int> targetFps{60};
std::atomic<float> fastForwardSpeedMultiplier{1.0f};
std::atomic<bool> limitFps{true};
std::atomic<bool> isFastForwardEnabled{false};
std::atomic<bool> fastForwardFrameSkip{true};

jobject globalCameraManager;
MelonDSAndroidCameraHandler* androidCameraHandler;

static const int64_t FRAME_DURATION_60FPS_NS = 16666666;
static const int64_t FRAME_DURATION_1000FPS_NS = 1000000; // 1ms. Used as frame time when fast-forward is enabled
ThreadSafePerformanceHintSession* performanceHintSession = nullptr;

extern "C"
{
JNIEXPORT void JNICALL
Java_me_magnum_melonds_MelonEmulator_setupEmulator(JNIEnv* env, jobject thiz, jobject emulatorConfiguration, jobject cameraManager, jobject screenshotBuffer)
{
    MelonDSAndroid::EmulatorConfiguration finalEmulatorConfiguration = MelonDSAndroidConfiguration::buildEmulatorConfiguration(env, emulatorConfiguration);
    fastForwardSpeedMultiplier = finalEmulatorConfiguration.fastForwardSpeedMultiplier;
    fastForwardFrameSkip = finalEmulatorConfiguration.fastForwardFrameSkip;

    globalCameraManager = env->NewGlobalRef(cameraManager);

    auto androidEventMessenger = std::make_shared<AndroidMelonEventMessenger>();
    androidCameraHandler = new MelonDSAndroidCameraHandler(jniEnvHandler, globalCameraManager);
    u32* screenshotBufferPointer = (u32*) env->GetDirectBufferAddress(screenshotBuffer);

    MelonDSAndroid::setConfiguration(std::move(finalEmulatorConfiguration));
    MelonDSAndroid::setup(androidCameraHandler, std::move(androidEventMessenger), screenshotBufferPointer, 0);
    paused = false;
}

JNIEXPORT void JNICALL
Java_me_magnum_melonds_MelonEmulator_setupCheats(JNIEnv* env, jobject thiz, jobjectArray cheats)
{
    jsize cheatCount = env->GetArrayLength(cheats);
    if (cheatCount < 1) {
        MelonDSAndroid::setCodeList(std::list<MelonDSAndroid::Cheat>());
        return;
    }

    jclass cheatClass = env->GetObjectClass(env->GetObjectArrayElement(cheats, 0));
    jfieldID codeField = env->GetFieldID(cheatClass, "code", "Ljava/lang/String;");

    std::list<MelonDSAndroid::Cheat> internalCheats;

    for (int i = 0; i < cheatCount; ++i) {
        jobject cheat = env->GetObjectArrayElement(cheats, i);
        jstring code = (jstring) env->GetObjectField(cheat, codeField);
        const char* codeStringPtr = env->GetStringUTFChars(code, JNI_FALSE);
        std::string codeString = codeStringPtr;
        // Since each part of a cheat code has 8 characters (4 bytes), we can add 1 to the length (to ensure that each part has a matching space separator) and divide by 9
        // (part length + space separator) to calculate the total number of parts in the cheat
        size_t codeLength = (codeString.size() + 1) / 9;

        bool isBad = false;
        std::size_t start = 0;
        std::size_t end = 0;

        MelonDSAndroid::Cheat internalCheat;
        internalCheat.code.reserve(codeLength);

        // Split code string into sections separated by a space
        while ((end = codeString.find(' ', start)) != std::string::npos) {
            if (end != start) {
                char* endPointer;
                std::string sectionString = codeString.substr(start, end - start);
                // Each code section must be 4 bytes (8 hex characters)
                if (sectionString.size() != 8) {
                    isBad = true;
                    break;
                }

                unsigned long section = strtoul(sectionString.c_str(), &endPointer, 16);
                if (*endPointer == 0) {
                    internalCheat.code.push_back((u32) section);
                } else {
                    isBad = true;
                    break;
                }
            }
            start = end + 1;
        }

        if (!isBad && end != start) {
            char* endPointer;
            std::string sectionString = codeString.substr(start, end - start);
            if (sectionString.size() != 8) {
                isBad = true;
            } else {
                unsigned long section = strtoul(sectionString.c_str(), &endPointer, 16);
                internalCheat.code.push_back((u32) section);
            }
        }

        env->ReleaseStringUTFChars(code, codeStringPtr);

        if (isBad) {
            continue;
        }

        internalCheats.push_back(internalCheat);
    }

    MelonDSAndroid::setCodeList(internalCheats);
}

JNIEXPORT void JNICALL
Java_me_magnum_melonds_MelonEmulator_setupAchievements(JNIEnv* env, jobject thiz, jobjectArray achievements, jobjectArray leaderboards, jstring richPresenceScript)
{
    std::list<MelonDSAndroid::RetroAchievements::RAAchievement> internalAchievements;
    std::list<MelonDSAndroid::RetroAchievements::RALeaderboard> internalLeaderboards;
    mapAchievementsFromJava(env, achievements, internalAchievements);
    mapLeaderboardsFromJava(env, leaderboards, internalLeaderboards);

    std::optional<std::string> richPresence = std::nullopt;

    if (richPresenceScript != nullptr)
    {
        jboolean isStringCopy;
        const char* richPresenceString = env->GetStringUTFChars(richPresenceScript, &isStringCopy);
        richPresence = richPresenceString;

        if (isStringCopy)
            env->ReleaseStringUTFChars(richPresenceScript, richPresenceString);
    }

    MelonDSAndroid::setupAchievements(internalAchievements, internalLeaderboards, richPresence);
}

JNIEXPORT void JNICALL
Java_me_magnum_melonds_MelonEmulator_unloadRetroAchievementsData(JNIEnv* env, jobject thiz)
{
    MelonDSAndroid::unloadRetroAchievementsData();
}

JNIEXPORT jstring JNICALL
Java_me_magnum_melonds_MelonEmulator_getRichPresenceStatus(JNIEnv* env, jobject thiz)
{
    std::string richPresenceString = MelonDSAndroid::getRichPresenceStatus();
    if (richPresenceString.empty())
        return nullptr;
    else
        return env->NewStringUTF(richPresenceString.c_str());
}

JNIEXPORT jobjectArray JNICALL
Java_me_magnum_melonds_MelonEmulator_getRuntimeAchievements(JNIEnv* env, jobject thiz)
{
    jclass simpleRuntimeAchievementClass = env->FindClass("me/magnum/melonds/domain/model/retroachievements/RASimpleRuntimeAchievement");
    jmethodID simpleRuntimeAchievementConstructor = env->GetMethodID(simpleRuntimeAchievementClass, "<init>", "(JII)V");

    auto runtimeAchievements = MelonDSAndroid::getRuntimeAchievements();

    jobjectArray achievements = env->NewObjectArray(runtimeAchievements.size(), simpleRuntimeAchievementClass, nullptr);

    int index = 0;
    for (const auto &item: runtimeAchievements)
    {
        jobject simpleRuntimeAchievement = env->NewObject(simpleRuntimeAchievementClass, simpleRuntimeAchievementConstructor, item.id, (jint) item.value, (jint) item.target);
        env->SetObjectArrayElement(achievements, index++, simpleRuntimeAchievement);
    }

    return achievements;
}

JNIEXPORT jint JNICALL
Java_me_magnum_melonds_MelonEmulator_loadRomInternal(JNIEnv* env, jobject thiz, jstring romPath, jstring sramPath, jint gbaSlotType, jstring gbaRomPath, jstring gbaSramPath)
{
    jboolean isCopy = JNI_FALSE;
    const char* rom = romPath == nullptr ? nullptr : env->GetStringUTFChars(romPath, &isCopy);
    const char* sram = sramPath == nullptr ? nullptr : env->GetStringUTFChars(sramPath, &isCopy);
    const char* gbaRom = gbaRomPath == nullptr ? nullptr : env->GetStringUTFChars(gbaRomPath, &isCopy);
    const char* gbaSram = gbaSramPath == nullptr ? nullptr : env->GetStringUTFChars(gbaSramPath, &isCopy);

    MelonDSAndroid::RomGbaSlotConfig* gbaSlotConfig = buildGbaSlotConfig((GbaSlotType) gbaSlotType, gbaRom, gbaSram);
    int result;
    {
        // Loading resets the console, which may begin/end the multiplayer instance
        std::lock_guard<std::mutex> interfaceLock(multiplayerInterfaceMutex);
        result = MelonDSAndroid::loadRom(rom, sram, gbaSlotConfig);
    }
    delete gbaSlotConfig;

    if (isCopy == JNI_TRUE) {
        if (romPath) env->ReleaseStringUTFChars(romPath, rom);
        if (sramPath) env->ReleaseStringUTFChars(sramPath, sram);
        if (gbaRomPath) env->ReleaseStringUTFChars(gbaRomPath, gbaRom);
        if (gbaSramPath) env->ReleaseStringUTFChars(gbaSramPath, gbaSram);
    }

    return result;
}

JNIEXPORT jint JNICALL
Java_me_magnum_melonds_MelonEmulator_bootFirmwareInternal(JNIEnv* env, jobject thiz) {
    std::lock_guard<std::mutex> interfaceLock(multiplayerInterfaceMutex);
    return MelonDSAndroid::bootFirmware();
}

JNIEXPORT void JNICALL
Java_me_magnum_melonds_MelonEmulator_startEmulation(JNIEnv* env, jobject thiz)
{
    stop = false;
    isThreadReallyPaused = false;
    limitFps = true;
    targetFps = 60;
    isFastForwardEnabled = false;
    MelonDSAndroid::setFrameSkipEnabled(false);

    {
        // From now on only the emulator thread drives the session. Any in-flight pump iteration is
        // serialized with the emulator thread by multiplayerInterfaceMutex
        std::lock_guard<std::mutex> lock(multiplayerMutex);
        multiplayerPumpActive = false;
    }

    pthread_mutex_init(&emuThreadMutex, NULL);
    pthread_cond_init(&emuThreadCond, NULL);
    pthread_create(&emuThread, NULL, emulate, NULL);
    pthread_setname_np(emuThread, "EmulatorThread");

    started = true;
}

JNIEXPORT void JNICALL
Java_me_magnum_melonds_MelonEmulator_presentFrame(JNIEnv* env, jobject thiz, jlong deadlineNs, jobject renderFrameCallback)
{
    jclass presentFrameWrapperClass = env->GetObjectClass(renderFrameCallback);
    jmethodID renderFrameMethodId = env->GetMethodID(presentFrameWrapperClass, "renderFrame", "(ZIZ)V");
    // Used to tell the frontend if the frame being presented is new, allowing it to skip redundant redraws
    static u64 lastPresentedFrameSequence = 0;

    std::optional<std::chrono::time_point<std::chrono::steady_clock>> deadlineTime;
    if (deadlineNs > 0)
    {
        std::chrono::nanoseconds deadline(deadlineNs);
        deadlineTime = std::make_optional(std::chrono::time_point<std::chrono::steady_clock>(deadline));
    }
    else
    {
        deadlineTime = std::nullopt;
    }

    Frame* presentationFrame = MelonDSAndroid::getPresentationFrame(deadlineTime);
    EGLDisplay currentDisplay = eglGetCurrentDisplay();

    if (presentationFrame != nullptr && presentationFrame->presentFence)
    {
        eglDestroySyncKHR(currentDisplay, presentationFrame->presentFence);
        presentationFrame->presentFence = 0;
    }

    if (presentationFrame != nullptr)
    {
        bool isNewFrame = presentationFrame->sequence != lastPresentedFrameSequence;
        lastPresentedFrameSequence = presentationFrame->sequence;

        eglWaitSyncKHR(currentDisplay, presentationFrame->renderFence, 0);
        env->CallVoidMethod(renderFrameCallback, renderFrameMethodId, true, (jint) presentationFrame->frameTexture, (jboolean) isNewFrame);
        EGLSyncKHR presentFence = eglCreateSyncKHR(currentDisplay, EGL_SYNC_FENCE_KHR, nullptr);
        presentationFrame->presentFence = presentFence;
    }
    else
    {
        lastPresentedFrameSequence = 0;
        env->CallVoidMethod(renderFrameCallback, renderFrameMethodId, false, 0, (jboolean) false);
    }
}

JNIEXPORT jfloat JNICALL
Java_me_magnum_melonds_MelonEmulator_getFPS(JNIEnv* env, jobject thiz)
{
    return fps;
}

JNIEXPORT void JNICALL
Java_me_magnum_melonds_MelonEmulator_pauseEmulation(JNIEnv* env, jobject thiz)
{
    if (started) {
        pthread_mutex_lock(&emuThreadMutex);
    }

    if (!stop) {
        paused = true;
    }

    if (started) {
        pthread_mutex_unlock(&emuThreadMutex);
    }

    // The emulator thread stops servicing the multiplayer session while paused
    setMultiplayerPumpActive(true);

    MelonDSAndroid::pause();
}

JNIEXPORT void JNICALL
Java_me_magnum_melonds_MelonEmulator_resumeEmulation(JNIEnv* env, jobject thiz)
{
    if (started) {
        pthread_mutex_lock(&emuThreadMutex);
    }

    if (!stop) {
        paused = false;
        if (started) {
            pthread_cond_broadcast(&emuThreadCond);
        }
    }

    if (started) {
        pthread_mutex_unlock(&emuThreadMutex);
    }

    // Once the game is running again, the emulator thread takes over the multiplayer session
    setMultiplayerPumpActive(!started);

    MelonDSAndroid::resume();
}

JNIEXPORT void JNICALL
Java_me_magnum_melonds_MelonEmulator_resetEmulation(JNIEnv* env, jobject thiz) {
    pthread_mutex_lock(&emuThreadMutex);
    if (!stop) {
        if (paused) {
            pthread_mutex_unlock(&emuThreadMutex);
        } else {
            pthread_mutex_unlock(&emuThreadMutex);
            Java_me_magnum_melonds_MelonEmulator_pauseEmulation(env, thiz);
        }

        // Make sure that the thread is really paused to avoid data corruption
        while (!isThreadReallyPaused);
        {
            std::lock_guard<std::mutex> interfaceLock(multiplayerInterfaceMutex);
            MelonDSAndroid::reset();
        }
        Java_me_magnum_melonds_MelonEmulator_resumeEmulation(env, thiz);
    } else {
        // If the emulation is stopping, just ignore it
        pthread_mutex_unlock(&emuThreadMutex);
    }
}

JNIEXPORT jboolean JNICALL
Java_me_magnum_melonds_MelonEmulator_saveStateInternal(JNIEnv* env, jobject thiz, jstring path)
{
    const char* saveStatePath = path == nullptr ? nullptr : env->GetStringUTFChars(path, JNI_FALSE);
    return MelonDSAndroid::saveState(saveStatePath);
}

JNIEXPORT jboolean JNICALL
Java_me_magnum_melonds_MelonEmulator_loadStateInternal(JNIEnv* env, jobject thiz, jstring path)
{
    const char* saveStatePath = path == nullptr ? nullptr : env->GetStringUTFChars(path, JNI_FALSE);
    return MelonDSAndroid::loadState(saveStatePath);
}

JNIEXPORT jboolean JNICALL
Java_me_magnum_melonds_MelonEmulator_loadRewindState(JNIEnv* env, jobject thiz, jobject rewindSaveState) {
    bool result = true;

    pthread_mutex_lock(&emuThreadMutex);
    if (!stop) {
        bool wasPaused = paused;
        if (paused) {
            pthread_mutex_unlock(&emuThreadMutex);
        } else {
            pthread_mutex_unlock(&emuThreadMutex);
            Java_me_magnum_melonds_MelonEmulator_pauseEmulation(env, thiz);
        }

        jclass rewindSaveStateClass = env->FindClass("me/magnum/melonds/ui/emulator/rewind/model/RewindSaveState");
        jfieldID bufferField = env->GetFieldID(rewindSaveStateClass, "buffer", "Ljava/nio/ByteBuffer;");
        jfieldID bufferContentSizeField = env->GetFieldID(rewindSaveStateClass, "bufferContentSize", "J");
        jfieldID screenshotBufferField = env->GetFieldID(rewindSaveStateClass, "screenshotBuffer", "Ljava/nio/ByteBuffer;");
        jfieldID frameField = env->GetFieldID(rewindSaveStateClass, "frame", "I");
        jobject buffer = env->GetObjectField(rewindSaveState, bufferField);
        jlong bufferContentSize = env->GetLongField(rewindSaveState, bufferContentSizeField);
        jobject screenshotBuffer = env->GetObjectField(rewindSaveState, screenshotBufferField);
        jint frame = (int) env->GetIntField(rewindSaveState, frameField);

        // Make sure that the thread is really paused to avoid data corruption
        while (!isThreadReallyPaused);

        melonDS::RewindSaveState state = melonDS::RewindSaveState {
            .buffer = (u8*) env->GetDirectBufferAddress(buffer),
            .bufferSize = (u32) env->GetDirectBufferCapacity(buffer),
            .bufferContentSize = (u32) bufferContentSize,
            .screenshot = (u8*) env->GetDirectBufferAddress(screenshotBuffer),
            .screenshotSize = (u32) env->GetDirectBufferCapacity(screenshotBuffer),
            .frame = frame
        };

        result = MelonDSAndroid::loadRewindState(state);

        // Resume emulation if it was running
        if (!wasPaused) {
            Java_me_magnum_melonds_MelonEmulator_resumeEmulation(env, thiz);
        }
    } else {
        // If the emulation is stopping, just ignore it
        pthread_mutex_unlock(&emuThreadMutex);
    }

    return result;
}

JNIEXPORT jobject JNICALL
Java_me_magnum_melonds_MelonEmulator_getRewindWindow(JNIEnv* env, jobject thiz) {
    auto currentRewindWindow = MelonDSAndroid::getRewindWindow();

    jclass rewindSaveStateClass = env->FindClass("me/magnum/melonds/ui/emulator/rewind/model/RewindSaveState");
    jmethodID rewindSaveStateConstructor = env->GetMethodID(rewindSaveStateClass, "<init>", "(Ljava/nio/ByteBuffer;JLjava/nio/ByteBuffer;I)V");

    jclass listClass = env->FindClass("java/util/ArrayList");
    jmethodID listConstructor = env->GetMethodID(listClass, "<init>", "()V");
    jmethodID listAddMethod = env->GetMethodID(listClass, "add", "(ILjava/lang/Object;)V");
    jobject rewindStateList = env->NewObject(listClass, listConstructor);

    int index = 0;
    for (auto state : currentRewindWindow.rewindStates) {
        jobject stateBuffer = env->NewDirectByteBuffer(state.buffer, state.bufferSize);
        jobject stateScreenshot = env->NewDirectByteBuffer(state.screenshot, state.screenshotSize);
        jobject rewindSaveState = env->NewObject(rewindSaveStateClass, rewindSaveStateConstructor, stateBuffer, (jlong) state.bufferContentSize, stateScreenshot, state.frame);
        env->CallVoidMethod(rewindStateList, listAddMethod, index++, rewindSaveState);
    }

    jclass rewindWindowClass = env->FindClass("me/magnum/melonds/ui/emulator/rewind/model/RewindWindow");
    jmethodID rewindWindowConstructor = env->GetMethodID(rewindWindowClass, "<init>", "(ILjava/util/ArrayList;)V");
    jobject rewindWindow = env->NewObject(rewindWindowClass, rewindWindowConstructor, currentRewindWindow.currentFrame, rewindStateList);
    return rewindWindow;
}

// Read by the UI without taking any lock
static std::atomic_bool multiplayerSessionActive{false};

// Serializes session/discovery setup and teardown, which may be requested from several threads
// (the settings screen and the ROM launch). Holding it guarantees that the current MPInterface
// instance is not replaced. Lock order: multiplayerLifecycleMutex -> multiplayerMutex -> multiplayerInterfaceMutex
static std::mutex multiplayerLifecycleMutex;

static melonDS::LAN* currentLanInterface()
{
    if (melonDS::MPInterface::GetType() != melonDS::MPInterface_LAN)
        return nullptr;
    return &static_cast<melonDS::LAN&>(melonDS::MPInterface::Get());
}

// Replaces the current interface, making sure that a LAN instance releases its sockets first.
// The LAN destructor does not close the discovery socket, which would keep the discovery port
// bound and make every following discovery attempt fail.
// Must be called with multiplayerLifecycleMutex and multiplayerInterfaceMutex held
static void replaceMultiplayerInterfaceLocked(melonDS::MPInterfaceType type)
{
    if (melonDS::LAN* lan = currentLanInterface())
    {
        lan->EndSession();
        lan->EndDiscovery();
    }
    melonDS::MPInterface::Set(type);
}

// Must be called with multiplayerLifecycleMutex held
static void shutdownMultiplayerSessionLocked()
{
    // The pump thread needs the interface lock to finish its iteration, so it must be stopped first
    stopMultiplayerPump();

    std::lock_guard<std::mutex> interfaceLock(multiplayerInterfaceMutex);
    if (melonDS::MPInterface::GetType() == melonDS::MPInterface_LAN)
        replaceMultiplayerInterfaceLocked(melonDS::MPInterface_Dummy);
    multiplayerSessionActive = false;
}

// Starts hosting a session if hostAddress is null. Otherwise, joins the session at hostAddress
static jboolean startMultiplayerSession(JNIEnv* env, jstring playerName, jstring hostAddress)
{
    std::lock_guard<std::mutex> lifecycleLock(multiplayerLifecycleMutex);
    shutdownMultiplayerSessionLocked();

    const char* name = env->GetStringUTFChars(playerName, nullptr);
    const char* host = hostAddress == nullptr ? nullptr : env->GetStringUTFChars(hostAddress, nullptr);

    bool result;
    {
        // Connecting may take a few seconds. A running game is always paused while the user is in
        // the settings, so blocking the emulator thread meanwhile is fine
        std::lock_guard<std::mutex> interfaceLock(multiplayerInterfaceMutex);
        replaceMultiplayerInterfaceLocked(melonDS::MPInterface_LAN);
        melonDS::LAN* lan = currentLanInterface();
        result = host == nullptr ? lan->StartHost(name, 2) : lan->StartClient(name, host);

        if (result)
            multiplayerSessionActive = true;
        else
            replaceMultiplayerInterfaceLocked(melonDS::MPInterface_Dummy);
    }

    env->ReleaseStringUTFChars(playerName, name);
    if (host != nullptr)
        env->ReleaseStringUTFChars(hostAddress, host);

    if (result)
        startMultiplayerPump();

    return result;
}

static jobjectArray toJavaStringArray(JNIEnv* env, const std::vector<std::string>& entries)
{
    jclass stringClass = env->FindClass("java/lang/String");
    jobjectArray result = env->NewObjectArray((jsize) entries.size(), stringClass, nullptr);
    for (jsize i = 0; i < (jsize) entries.size(); i++)
    {
        jstring entryString = env->NewStringUTF(entries[i].c_str());
        env->SetObjectArrayElement(result, i, entryString);
        env->DeleteLocalRef(entryString);
    }
    return result;
}

JNIEXPORT jboolean JNICALL
Java_me_magnum_melonds_MelonEmulator_multiplayerStartHost(JNIEnv* env, jobject thiz, jstring playerName)
{
    return startMultiplayerSession(env, playerName, nullptr);
}

JNIEXPORT jboolean JNICALL
Java_me_magnum_melonds_MelonEmulator_multiplayerJoin(JNIEnv* env, jobject thiz, jstring playerName, jstring hostAddress)
{
    return startMultiplayerSession(env, playerName, hostAddress);
}

JNIEXPORT jboolean JNICALL
Java_me_magnum_melonds_MelonEmulator_multiplayerIsActive(JNIEnv* env, jobject thiz)
{
    return multiplayerSessionActive;
}

// Each entry has the format "<name>|<status>|<ping>|<is local player>". Status: 1=client, 2=host, 3=connecting, 4=disconnected
JNIEXPORT jobjectArray JNICALL
Java_me_magnum_melonds_MelonEmulator_multiplayerGetPlayers(JNIEnv* env, jobject thiz)
{
    std::vector<std::string> entries;

    // Called from the UI thread, so never wait for a connection attempt to finish. GetPlayerList() is
    // internally synchronized, so only the instance's lifetime needs to be guaranteed
    std::unique_lock<std::mutex> lifecycleLock(multiplayerLifecycleMutex, std::try_to_lock);
    melonDS::LAN* lan = lifecycleLock.owns_lock() && multiplayerSessionActive ? currentLanInterface() : nullptr;
    if (lan != nullptr)
    {
        for (const auto& player : lan->GetPlayerList())
        {
            char name[33];
            strncpy(name, player.Name, 32);
            name[32] = '\0';

            char entry[96];
            snprintf(entry, sizeof(entry), "%s|%d|%u|%d", name, (int) player.Status, player.Ping, player.IsLocalPlayer ? 1 : 0);
            entries.emplace_back(entry);
        }
    }
    return toJavaStringArray(env, entries);
}


JNIEXPORT jboolean JNICALL
Java_me_magnum_melonds_MelonEmulator_multiplayerStartDiscovery(JNIEnv* env, jobject thiz)
{
    std::lock_guard<std::mutex> lifecycleLock(multiplayerLifecycleMutex);

    // Never interfere with a session that is already running
    if (multiplayerSessionActive)
        return JNI_FALSE;

    std::lock_guard<std::mutex> interfaceLock(multiplayerInterfaceMutex);
    replaceMultiplayerInterfaceLocked(melonDS::MPInterface_LAN);
    bool result = currentLanInterface()->StartDiscovery();
    if (!result)
        replaceMultiplayerInterfaceLocked(melonDS::MPInterface_Dummy);
    return result;
}

// Each entry has the format "<address>|<session name>|<players>|<max players>"
JNIEXPORT jobjectArray JNICALL
Java_me_magnum_melonds_MelonEmulator_multiplayerPollSessions(JNIEnv* env, jobject thiz)
{
    std::vector<std::string> entries;

    std::lock_guard<std::mutex> lifecycleLock(multiplayerLifecycleMutex);
    if (!multiplayerSessionActive)
    {
        std::map<u32, melonDS::LAN::DiscoveryData> sessions;
        {
            std::lock_guard<std::mutex> interfaceLock(multiplayerInterfaceMutex);
            if (melonDS::LAN* lan = currentLanInterface())
            {
                lan->Process();
                sessions = lan->GetDiscoveryList();
            }
        }

        for (const auto& [address, data] : sessions)
        {
            char sessionName[sizeof(data.SessionName) + 1];
            memcpy(sessionName, data.SessionName, sizeof(data.SessionName));
            sessionName[sizeof(data.SessionName)] = '\0';

            char entry[160];
            snprintf(entry, sizeof(entry), "%u.%u.%u.%u|%s|%d|%d",
                     (address >> 24) & 0xFF, (address >> 16) & 0xFF, (address >> 8) & 0xFF, address & 0xFF,
                     sessionName, data.NumPlayers, data.MaxPlayers);
            entries.emplace_back(entry);
        }
    }
    return toJavaStringArray(env, entries);
}

JNIEXPORT void JNICALL
Java_me_magnum_melonds_MelonEmulator_multiplayerStopDiscovery(JNIEnv* env, jobject thiz)
{
    std::lock_guard<std::mutex> lifecycleLock(multiplayerLifecycleMutex);
    if (!multiplayerSessionActive && melonDS::MPInterface::GetType() == melonDS::MPInterface_LAN)
    {
        std::lock_guard<std::mutex> interfaceLock(multiplayerInterfaceMutex);
        replaceMultiplayerInterfaceLocked(melonDS::MPInterface_Dummy);
    }
}

JNIEXPORT void JNICALL
Java_me_magnum_melonds_MelonEmulator_multiplayerStop(JNIEnv* env, jobject thiz)
{
    std::lock_guard<std::mutex> lifecycleLock(multiplayerLifecycleMutex);
    shutdownMultiplayerSessionLocked();
}

JNIEXPORT void JNICALL
Java_me_magnum_melonds_MelonEmulator_stopEmulation(JNIEnv* env, jobject thiz)
{
    if (started)
    {
        pthread_mutex_lock(&emuThreadMutex);
        stop = true;
        paused = false;
        started = false;
        pthread_cond_broadcast(&emuThreadCond);
        pthread_mutex_unlock(&emuThreadMutex);

        pthread_join(emuThread, NULL);
        pthread_mutex_destroy(&emuThreadMutex);
        pthread_cond_destroy(&emuThreadCond);
    }

    {
        // Destroying the console ends its multiplayer instance
        std::lock_guard<std::mutex> interfaceLock(multiplayerInterfaceMutex);
        MelonDSAndroid::cleanup();
    }

    if (multiplayerSessionActive)
    {
        // The session outlives the game, so hand it back to the background pump
        std::lock_guard<std::mutex> lock(multiplayerMutex);
        multiplayerPumpActive = true;
        multiplayerPumpCondition.notify_all();
    }

    env->DeleteGlobalRef(globalCameraManager);

    globalCameraManager = nullptr;

    delete androidCameraHandler;
}

JNIEXPORT void JNICALL
Java_me_magnum_melonds_MelonEmulator_onScreenTouch(JNIEnv* env, jobject thiz, jint x, jint y)
{
    MelonDSAndroid::touchScreen(x, y);
}

JNIEXPORT void JNICALL
Java_me_magnum_melonds_MelonEmulator_onScreenRelease(JNIEnv* env, jobject thiz)
{
    MelonDSAndroid::releaseScreen();
}

JNIEXPORT void JNICALL
Java_me_magnum_melonds_MelonEmulator_onKeyPress(JNIEnv* env, jobject thiz, jint key)
{
    MelonDSAndroid::pressKey(key);
}

JNIEXPORT void JNICALL
Java_me_magnum_melonds_MelonEmulator_onKeyRelease(JNIEnv* env, jobject thiz, jint key)
{
    MelonDSAndroid::releaseKey(key);
}

JNIEXPORT void JNICALL
Java_me_magnum_melonds_MelonEmulator_updateMotionData(JNIEnv* env, jobject thiz, jfloat ax, jfloat ay, jfloat az, jfloat rx, jfloat ry, jfloat rz)
{
    MelonDSAndroid::updateMotionData(ax, ay, az, rx, ry, rz);
}

JNIEXPORT jboolean JNICALL
Java_me_magnum_melonds_MelonEmulator_takeScreenshot(JNIEnv* env, jobject thiz)
{
    return MelonDSAndroid::takeScreenshot();
}

JNIEXPORT void JNICALL
Java_me_magnum_melonds_MelonEmulator_setFastForwardEnabled(JNIEnv* env, jobject thiz, jboolean enabled)
{
    isFastForwardEnabled = enabled;
    MelonDSAndroid::setFrameSkipEnabled(enabled && fastForwardFrameSkip);
    if (enabled) {
        limitFps = fastForwardSpeedMultiplier > 0;
        targetFps = 60 * fastForwardSpeedMultiplier;
    } else {
        limitFps = true;
        targetFps = 60;
    }

    if (performanceHintSession != nullptr) {
        if (enabled) {
            if (fastForwardSpeedMultiplier > 0) {
                auto frameDurationNs = static_cast<int64_t>(FRAME_DURATION_60FPS_NS / fastForwardSpeedMultiplier);
                performanceHintSession->updateTargetWorkDuration(frameDurationNs);
            } else {
                performanceHintSession->updateTargetWorkDuration(FRAME_DURATION_1000FPS_NS);
            }
        } else {
            performanceHintSession->updateTargetWorkDuration(FRAME_DURATION_60FPS_NS);
        }
    }
}

JNIEXPORT void JNICALL
Java_me_magnum_melonds_MelonEmulator_setMicrophoneEnabled(JNIEnv* env, jobject thiz, jboolean enabled)
{
    if (enabled)
        MelonDSAndroid::userEnableMic();
    else
        MelonDSAndroid::userDisableMic();
}

JNIEXPORT void JNICALL
Java_me_magnum_melonds_MelonEmulator_updateEmulatorConfiguration(JNIEnv* env, jobject thiz, jobject emulatorConfiguration)
{
    MelonDSAndroid::EmulatorConfiguration newConfiguration = MelonDSAndroidConfiguration::buildEmulatorConfiguration(env, emulatorConfiguration);

    fastForwardSpeedMultiplier = newConfiguration.fastForwardSpeedMultiplier;
    fastForwardFrameSkip = newConfiguration.fastForwardFrameSkip;

    MelonDSAndroid::updateEmulatorConfiguration(std::make_unique<MelonDSAndroid::EmulatorConfiguration>(std::move(newConfiguration)));
    MelonDSAndroid::setFrameSkipEnabled(isFastForwardEnabled && fastForwardFrameSkip);

    if (isFastForwardEnabled) {
        limitFps = fastForwardSpeedMultiplier > 0;
        targetFps = 60 * fastForwardSpeedMultiplier;

        if (performanceHintSession != nullptr) {
            if (fastForwardSpeedMultiplier > 0) {
                auto frameDurationNs = static_cast<int64_t>(FRAME_DURATION_60FPS_NS / fastForwardSpeedMultiplier);
                performanceHintSession->updateTargetWorkDuration(frameDurationNs);
            } else {
                performanceHintSession->updateTargetWorkDuration(FRAME_DURATION_1000FPS_NS);
            }
        }
    }
}
}

MelonDSAndroid::RomGbaSlotConfig* buildGbaSlotConfig(GbaSlotType slotType, const char* romPath, const char* savePath)
{
    if (slotType == GbaSlotType::GBA_ROM && romPath != nullptr)
    {
        MelonDSAndroid::RomGbaSlotConfigGbaRom* gbaSlotConfigGbaRom = new MelonDSAndroid::RomGbaSlotConfigGbaRom {
            .romPath = std::string(romPath),
            .savePath = savePath ? std::string(savePath) : "",
        };
        return (MelonDSAndroid::RomGbaSlotConfig*) gbaSlotConfigGbaRom;
    }
    else if (slotType == GbaSlotType::RUMBLE_PAK)
    {
        return (MelonDSAndroid::RomGbaSlotConfig*) new MelonDSAndroid::RomGbaSlotRumblePak;
    }
    else if (slotType == GbaSlotType::MEMORY_EXPANSION)
    {
        return (MelonDSAndroid::RomGbaSlotConfig*) new MelonDSAndroid::RomGbaSlotConfigMemoryExpansion;
    }
    else if (slotType == GbaSlotType::MOTION_PAK_HOMEBREW)
    {
        return (MelonDSAndroid::RomGbaSlotConfig*) new MelonDSAndroid::RomGbaSlotMotionPakHomebrew;
    }
    else if (slotType == GbaSlotType::MOTION_PAK_RETAIL)
    {
        return (MelonDSAndroid::RomGbaSlotConfig*) new MelonDSAndroid::RomGbaSlotMotionPakRetail;
    }
    else
    {
        return (MelonDSAndroid::RomGbaSlotConfig*) new MelonDSAndroid::RomGbaSlotConfigNone;
    }
}

double getCurrentMillis() {
    timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec * 1000.0) + now.tv_nsec / 1000000.0;
}

void* emulate(void*)
{
    double startTick = getCurrentMillis();
    double lastTick = startTick;
    double lastMeasureFpsTick = startTick;
    double frameLimitError = 0.0;

    MelonDSAndroid::start();

    auto manager = PerformanceHintManagerFactory::create(jniEnvHandler);
    performanceHintSession = new ThreadSafePerformanceHintSession(std::move(manager));
    if (performanceHintSession != nullptr) {
        performanceHintSession->createSession(gettid(), FRAME_DURATION_60FPS_NS);
    }

    for (;;)
    {
        pthread_mutex_lock(&emuThreadMutex);
        if (paused) {
            isThreadReallyPaused = true;
            while (paused && !stop)
                pthread_cond_wait(&emuThreadCond, &emuThreadMutex);

            frameLimitError = 0;
            lastTick = getCurrentMillis();
            isThreadReallyPaused = false;
        }

        if (stop) {
            pthread_mutex_unlock(&emuThreadMutex);
            break;
        }

        pthread_mutex_unlock(&emuThreadMutex);

        auto frameStart = std::chrono::steady_clock::now();

        u32 nLines;
        {
            // The frame may use the multiplayer interface (processing and sending/receiving packets)
            std::lock_guard<std::mutex> interfaceLock(multiplayerInterfaceMutex);
            // The background pump is idle while a game is running, so the session must be serviced here.
            // Otherwise the host never accepts connections, stops advertising itself and player updates
            // are never received. Games only exchange packets while their wireless mode is active.
            melonDS::MPInterface::Get().Process();
            nLines = MelonDSAndroid::loop();
        }

        auto frameDuration = std::chrono::steady_clock::now() - frameStart;
        if (performanceHintSession != nullptr)
            performanceHintSession->reportActualWorkDuration(std::chrono::nanoseconds(frameDuration).count());

        double currentTick = getCurrentMillis();
        double delay = currentTick - lastTick;

        // All times are in ms
        double frameTimeStep = (double) nLines / ((float) targetFps * 263.0) * 1000.0;
        if (frameTimeStep < 1)
            frameTimeStep = 1;

        if (limitFps)
        {
            frameLimitError += frameTimeStep - delay;
            if (frameLimitError < -frameTimeStep)
                frameLimitError = -frameTimeStep;
            if (frameLimitError > frameTimeStep)
                frameLimitError = frameTimeStep;

            if (round(frameLimitError) > 0.0)
            {
                timespec sleepTime = {
                    .tv_sec = 0,
                    .tv_nsec = (long) (frameLimitError * 1000000),
                };
                clock_nanosleep(CLOCK_MONOTONIC, 0, &sleepTime, nullptr);
                double timeAfterSleep = getCurrentMillis();
                frameLimitError -= timeAfterSleep - currentTick;
                currentTick = timeAfterSleep;
            }

            lastTick = currentTick;
        } else {
            frameLimitError = 0;
            lastTick = getCurrentMillis();
        }

        observedFrames++;
        if (observedFrames >= 30) {
            fps = (observedFrames * 1000.0) / (lastTick - lastMeasureFpsTick);
            lastMeasureFpsTick = lastTick;
            observedFrames = 0;
        }
    }

    if (performanceHintSession != nullptr) {
        performanceHintSession->destroySession();

        delete performanceHintSession;
        performanceHintSession = nullptr;
    }

    MelonDSAndroid::stop();
    pthread_exit(NULL);
}