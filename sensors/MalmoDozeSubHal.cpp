/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Multihal V2.1 sub-HAL that splits Motorola's multiplexed touchscreen
 * dt-gesture evdev events into standard AOSP one-shot wakeup sensors:
 *   - org.lineageos.sensor.double_tap (KEY_F4 / BTN_TRIGGER_HAPPY6)
 *   - org.lineageos.sensor.udfps      (KEY_F2 / BTN_TRIGGER_HAPPY4)
 */

#define LOG_TAG "sensors.malmo_doze"

#include "V2_1/SubHal.h"

#include <android/hardware/sensors/2.1/types.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <log/log.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <utils/SystemClock.h>

#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using ::android::sp;
using ::android::hardware::hidl_handle;
using ::android::hardware::hidl_string;
using ::android::hardware::hidl_vec;
using ::android::hardware::Return;
using ::android::hardware::Void;
using ::android::hardware::sensors::V1_0::MetaDataEventType;
using ::android::hardware::sensors::V1_0::OperationMode;
using ::android::hardware::sensors::V1_0::RateLevel;
using ::android::hardware::sensors::V1_0::Result;
using ::android::hardware::sensors::V1_0::SensorFlagBits;
using ::android::hardware::sensors::V1_0::SensorStatus;
using ::android::hardware::sensors::V1_0::SharedMemInfo;
using ::android::hardware::sensors::V2_0::implementation::ScopedWakelock;
using ::android::hardware::sensors::V2_1::Event;
using ::android::hardware::sensors::V2_1::ISensors;
using ::android::hardware::sensors::V2_1::SensorInfo;
using ::android::hardware::sensors::V2_1::SensorType;
using ::android::hardware::sensors::V2_1::implementation::IHalProxyCallback;
using ::android::hardware::sensors::V2_1::implementation::ISensorsSubHal;

constexpr int32_t kHandleDoubleTap = 1;
constexpr int32_t kHandleUdfps = 2;
constexpr int32_t kSensorTypeBase = static_cast<int32_t>(SensorType::DEVICE_PRIVATE_BASE) + 100;

constexpr char kDtGestureEnablePath[] = "/sys/class/sensors/dt-gesture/enable";
constexpr float kUdfpsCenterX = 540.0f;
constexpr float kUdfpsCenterY = 2154.0f;
constexpr float kUdfpsDiameter = 182.0f;

static SensorInfo makeOneShotSensorInfo(int32_t handle, const char* name, const char* typeStr,
                                        int32_t typeInt, float maxRange) {
    SensorInfo info{};
    info.sensorHandle = handle;
    info.name = name;
    info.vendor = "Motorola";
    info.version = 1;
    info.type = static_cast<SensorType>(typeInt);
    info.typeAsString = typeStr;
    info.maxRange = maxRange;
    info.resolution = 1.0f;
    info.power = 0.0f;
    info.minDelay = -1;
    info.fifoReservedEventCount = 0;
    info.fifoMaxEventCount = 0;
    info.requiredPermission = "";
    info.maxDelay = 0;
    info.flags = static_cast<uint32_t>(SensorFlagBits::ONE_SHOT_MODE) |
                 static_cast<uint32_t>(SensorFlagBits::WAKE_UP);
    return info;
}

class MalmoDozeSubHal final : public ISensorsSubHal {
  public:
    MalmoDozeSubHal() {
        mSensors.push_back(makeOneShotSensorInfo(
                kHandleDoubleTap, "Double Tap Sensor", "org.lineageos.sensor.double_tap",
                kSensorTypeBase + 1, 1.0f));
        mSensors.push_back(makeOneShotSensorInfo(
                kHandleUdfps, "UDFPS Long Press Sensor", "org.lineageos.sensor.udfps",
                kSensorTypeBase + 2, 2400.0f));

        if (pipe2(mWakePipe, O_CLOEXEC | O_NONBLOCK) < 0) {
            ALOGE("pipe2 failed: %s", strerror(errno));
            mWakePipe[0] = -1;
            mWakePipe[1] = -1;
        }
        tryOpenInputLocked();
        mThread = std::thread(&MalmoDozeSubHal::pollLoop, this);
    }

    ~MalmoDozeSubHal() override {
        mStop = true;
        wakePollThread();
        if (mThread.joinable()) {
            mThread.join();
        }
        std::lock_guard<std::mutex> lock(mLock);
        closeInputLocked();
        for (int i = 0; i < 2; i++) {
            if (mWakePipe[i] >= 0) {
                close(mWakePipe[i]);
                mWakePipe[i] = -1;
            }
        }
    }

    Return<void> getSensorsList_2_1(ISensors::getSensorsList_2_1_cb _hidl_cb) override {
        _hidl_cb(mSensors);
        return Void();
    }

    Return<Result> initialize(const sp<IHalProxyCallback>& halProxyCallback) override {
        {
            std::lock_guard<std::mutex> lock(mLock);
            mCallback = halProxyCallback;
            mOpMode = OperationMode::NORMAL;
            mDoubleTapEnabled = false;
            mUdfpsEnabled = false;
            writeDtGestureEnable(false);
            if (mInputFd < 0) {
                tryOpenInputLocked();
            }
        }
        wakePollThread();
        return Result::OK;
    }

    Return<Result> setOperationMode(OperationMode mode) override {
        if (mode != OperationMode::NORMAL && mode != OperationMode::DATA_INJECTION) {
            return Result::BAD_VALUE;
        }
        std::lock_guard<std::mutex> lock(mLock);
        mOpMode = mode;
        return Result::OK;
    }

    Return<Result> activate(int32_t sensorHandle, bool enabled) override {
        bool needWake = false;
        {
            std::lock_guard<std::mutex> lock(mLock);
            if (sensorHandle != kHandleDoubleTap && sensorHandle != kHandleUdfps) {
                return Result::BAD_VALUE;
            }
            if (enabled && mInputFd < 0) {
                needWake = tryOpenInputLocked();
            }
            if (sensorHandle == kHandleDoubleTap) {
                mDoubleTapEnabled = enabled;
            } else {
                mUdfpsEnabled = enabled;
            }
            syncDtGestureSysfsLocked();
        }
        if (needWake) {
            wakePollThread();
        }
        return Result::OK;
    }

    Return<Result> batch(int32_t sensorHandle, int64_t /* samplingPeriodNs */,
                         int64_t /* maxReportLatencyNs */) override {
        if (sensorHandle != kHandleDoubleTap && sensorHandle != kHandleUdfps) {
            return Result::BAD_VALUE;
        }
        return Result::OK;
    }

    Return<Result> flush(int32_t sensorHandle) override {
        if (sensorHandle != kHandleDoubleTap && sensorHandle != kHandleUdfps) {
            return Result::BAD_VALUE;
        }
        return Result::BAD_VALUE;  // One-shot sensors do not support flush.
    }

    Return<Result> injectSensorData_2_1(const Event& /* event */) override {
        return Result::INVALID_OPERATION;
    }

    Return<void> registerDirectChannel(const SharedMemInfo& /* mem */,
                                       ISensors::registerDirectChannel_cb _hidl_cb) override {
        _hidl_cb(Result::INVALID_OPERATION, -1);
        return Void();
    }

    Return<Result> unregisterDirectChannel(int32_t /* channelHandle */) override {
        return Result::INVALID_OPERATION;
    }

    Return<void> configDirectReport(int32_t /* sensorHandle */, int32_t /* channelHandle */,
                                    RateLevel /* rate */,
                                    ISensors::configDirectReport_cb _hidl_cb) override {
        _hidl_cb(Result::INVALID_OPERATION, 0);
        return Void();
    }

    Return<void> debug(const hidl_handle& fd, const hidl_vec<hidl_string>& /* args */) override {
        if (fd.getNativeHandle() == nullptr || fd->numFds < 1) {
            return Void();
        }
        std::lock_guard<std::mutex> lock(mLock);
        FILE* out = fdopen(dup(fd->data[0]), "w");
        if (out != nullptr) {
            fprintf(out, "MalmoDozeSubHal: inputFd=%d doubleTap=%d udfps=%d\n",
                    mInputFd, mDoubleTapEnabled ? 1 : 0, mUdfpsEnabled ? 1 : 0);
            fclose(out);
        }
        return Void();
    }

    const std::string getName() override { return "MalmoDozeSubHal"; }

  private:
    bool tryOpenInputLocked() {
        if (mInputFd >= 0) {
            return false;
        }
        DIR* dir = opendir("/dev/input");
        if (!dir) {
            ALOGW("opendir(/dev/input) failed: %s", strerror(errno));
            return false;
        }
        struct dirent* ent;
        while ((ent = readdir(dir)) != nullptr) {
            if (strncmp(ent->d_name, "event", 5) != 0) {
                continue;
            }
            std::string path = std::string("/dev/input/") + ent->d_name;
            int fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0) {
                continue;
            }
            char name[128] = "";
            if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) >= 0 &&
                (strcmp(name, "double-tap") == 0 || strcmp(name, "dt-gesture") == 0)) {
                if (ioctl(fd, EVIOCGRAB, 1) < 0) {
                    ALOGW("EVIOCGRAB failed on %s (%s): %s", path.c_str(), name, strerror(errno));
                } else {
                    ALOGI("Opened and grabbed %s (%s)", path.c_str(), name);
                }
                mInputFd = fd;
                closedir(dir);
                return true;
            }
            close(fd);
        }
        closedir(dir);
        return false;
    }

    void closeInputLocked() {
        if (mInputFd >= 0) {
            ioctl(mInputFd, EVIOCGRAB, 0);
            close(mInputFd);
            mInputFd = -1;
        }
    }

    static void writeDtGestureEnable(bool enable) {
        int fd = open(kDtGestureEnablePath, O_WRONLY | O_CLOEXEC);
        if (fd < 0) {
            ALOGW("open(%s) failed: %s", kDtGestureEnablePath, strerror(errno));
            return;
        }
        const char val = enable ? '1' : '0';
        if (write(fd, &val, 1) < 0) {
            ALOGW("write(%s, %c) failed: %s", kDtGestureEnablePath, val, strerror(errno));
        }
        close(fd);
    }

    void syncDtGestureSysfsLocked() {
        bool any = mDoubleTapEnabled || mUdfpsEnabled;
        if (any != mSysfsEnabled) {
            writeDtGestureEnable(any);
            mSysfsEnabled = any;
        }
    }

    void wakePollThread() {
        if (mWakePipe[1] >= 0) {
            char b = '1';
            if (write(mWakePipe[1], &b, 1) < 0 && errno != EAGAIN) {
                ALOGW("wake pipe write failed: %s", strerror(errno));
            }
        }
    }

    void drainWakePipe() {
        if (mWakePipe[0] < 0) {
            return;
        }
        char buf[64];
        while (read(mWakePipe[0], buf, sizeof(buf)) > 0) {
        }
    }

    void pollLoop() {
        while (!mStop.load()) {
            int inFd = -1;
            {
                std::lock_guard<std::mutex> lock(mLock);
                inFd = mInputFd;
            }

            struct pollfd fds[2]{};
            fds[0].fd = mWakePipe[0];
            fds[0].events = POLLIN;
            nfds_t nfds = 1;
            if (inFd >= 0) {
                fds[1].fd = inFd;
                fds[1].events = POLLIN;
                nfds = 2;
            }

            int rc = poll(fds, nfds, -1);
            if (rc < 0) {
                if (errno == EINTR) {
                    continue;
                }
                ALOGE("poll failed: %s", strerror(errno));
                break;
            }
            if (fds[0].revents & POLLIN) {
                drainWakePipe();
            }
            if (nfds == 2) {
                if (fds[1].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                    std::lock_guard<std::mutex> lock(mLock);
                    closeInputLocked();
                    continue;
                }
                if (fds[1].revents & POLLIN) {
                    handleInputFd(inFd);
                }
            }
        }
    }

    void handleInputFd(int fd) {
        struct input_event evs[32];
        ssize_t n;
        while ((n = read(fd, evs, sizeof(evs))) > 0) {
            size_t count = static_cast<size_t>(n) / sizeof(evs[0]);
            for (size_t i = 0; i < count; i++) {
                const struct input_event& ev = evs[i];
                if (ev.type != EV_KEY || ev.value == 0) {
                    continue;
                }
                const bool isDoubleTap =
                        (ev.code == KEY_F4 || ev.code == BTN_TRIGGER_HAPPY6);
                const bool isUdfps =
                        (ev.code == KEY_F2 || ev.code == BTN_TRIGGER_HAPPY4);
                if (!isDoubleTap && !isUdfps) {
                    continue;
                }

                sp<IHalProxyCallback> cb;
                std::vector<Event> outEvents;
                {
                    std::lock_guard<std::mutex> lock(mLock);
                    if (!mCallback || mOpMode != OperationMode::NORMAL) {
                        continue;
                    }
                    if (isDoubleTap && mDoubleTapEnabled) {
                        mDoubleTapEnabled = false;
                        syncDtGestureSysfsLocked();
                        Event out{};
                        out.sensorHandle = kHandleDoubleTap;
                        out.sensorType = static_cast<SensorType>(kSensorTypeBase + 1);
                        out.timestamp = ::android::elapsedRealtimeNano();
                        out.u.data[0] = 1.0f;
                        outEvents.push_back(out);
                        cb = mCallback;
                    } else if (isUdfps && mUdfpsEnabled) {
                        mUdfpsEnabled = false;
                        syncDtGestureSysfsLocked();
                        Event out{};
                        out.sensorHandle = kHandleUdfps;
                        out.sensorType = static_cast<SensorType>(kSensorTypeBase + 2);
                        out.timestamp = ::android::elapsedRealtimeNano();
                        out.u.data[0] = kUdfpsCenterX;
                        out.u.data[1] = kUdfpsCenterY;
                        out.u.data[2] = 0.0f;
                        out.u.data[3] = kUdfpsDiameter;
                        out.u.data[4] = kUdfpsDiameter;
                        outEvents.push_back(out);
                        cb = mCallback;
                    }
                }
                if (cb && !outEvents.empty()) {
                    ScopedWakelock wakelock = cb->createScopedWakelock(true);
                    cb->postEvents(outEvents, std::move(wakelock));
                }
            }
        }
    }

    std::vector<SensorInfo> mSensors;
    std::mutex mLock;
    sp<IHalProxyCallback> mCallback;
    OperationMode mOpMode = OperationMode::NORMAL;
    int mInputFd = -1;
    int mWakePipe[2] = {-1, -1};
    bool mDoubleTapEnabled = false;
    bool mUdfpsEnabled = false;
    bool mSysfsEnabled = false;
    std::atomic_bool mStop{false};
    std::thread mThread;
};

}  // namespace

__attribute__((visibility("default"))) extern "C" ISensorsSubHal* sensorsHalGetSubHal_2_1(
        uint32_t* version) {
    static MalmoDozeSubHal subHal;
    *version = SUB_HAL_2_1_VERSION;
    return &subHal;
}
