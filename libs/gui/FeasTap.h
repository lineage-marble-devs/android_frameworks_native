/*
 * Copyright (C) 2026 zclkkk
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#if __has_include(<linux/feas.h>)
#include <linux/feas.h>
#include <android-base/parseint.h>
#include <cerrno>
#include <fcntl.h>
#include <gui/BufferItem.h>
#include <sys/ioctl.h>
#include <ui/Fence.h>
#include <ui/Size.h>
#include <unistd.h>

#if defined(__BIONIC__)
#include <sys/system_properties.h>
#endif

#include <atomic>
#include <cstdint>
#include <limits>
#include <mutex>

namespace android::feas {

static_assert(sizeof(feas_frame_info) == 32);
enum class FrameEvent : unsigned long {
    Available = FEAS_IOC_FRAME,
    Replaced = FEAS_IOC_REPLACED,
};

/*
 * Opaque monotonic session epoch (0 = inactive, >0 = active session).
 * Exposes zero foreground UID/package identity to third-party apps: non-target
 * rendering processes receive -EPERM from /dev/feas once per epoch and cache
 * mDeniedSeq in-process for ~2 ns zero-syscall rejection thereafter.
 */
constexpr const char* kFeasSeqProp = "vendor.powerhal.feas.seq";
constexpr const char* kFeasDevPath = "/dev/feas";

class FeasClient {
public:
    static FeasClient& instance() {
        static FeasClient sClient;
        return sClient;
    }

    bool isActiveForCurrentProcess(uint32_t* outSessionSeq = nullptr) {
#if defined(__BIONIC__)
        static const uint32_t kAppId = static_cast<uint32_t>(::getuid()) % 100000U;
        if (kAppId < 10000U) {
            return false;
        }

        const prop_info* pi = mPropInfo.load(std::memory_order_acquire);
        if (pi == nullptr) {
            const uint32_t areaSerial = __system_property_area_serial();
            if (areaSerial == mAreaSerial.load(std::memory_order_relaxed)) {
                return false;
            }
            std::lock_guard<std::mutex> lock(mMutex);
            pi = mPropInfo.load(std::memory_order_relaxed);
            if (pi == nullptr) {
                pi = __system_property_find(kFeasSeqProp);
                mAreaSerial.store(areaSerial, std::memory_order_relaxed);
                if (pi == nullptr) {
                    return false;
                }
                mPropInfo.store(pi, std::memory_order_release);
            }
        }

        const uint32_t curSerial = __system_property_serial(pi);
        if (curSerial != mPropSerial.load(std::memory_order_acquire)) {
            refreshSessionSeq(pi);
        }

        const uint32_t seq = mSessionSeq.load(std::memory_order_relaxed);
        if (seq == 0U || seq == mDeniedSeq.load(std::memory_order_relaxed)) {
            return false;
        }
        if (outSessionSeq != nullptr) {
            *outSessionSeq = seq;
        }
        return true;
#else
        (void)outSessionSeq;
        return false;
#endif
    }

    void notifyFrame(uint32_t localProducerId, const ui::Size& requestedSize,
                     const ui::Size& activeSize, const BufferItem& item,
                     FrameEvent event, uint32_t sessionSeq) {
        int fd = mFd.load(std::memory_order_acquire);
        if (fd < 0) {
            fd = ensureDeviceOpened(sessionSeq);
            if (fd < 0) {
                return;
            }
        }

        static const uint64_t kPidPrefix =
                static_cast<uint64_t>(static_cast<uint32_t>(::getpid())) << 32U;

        uint32_t width = 0U;
        uint32_t height = 0U;
        if (requestedSize.width > 1 && requestedSize.height > 1) {
            width = static_cast<uint32_t>(requestedSize.width);
            height = static_cast<uint32_t>(requestedSize.height);
        } else if (!item.mCrop.isEmpty() && item.mCrop.width() > 1 && item.mCrop.height() > 1) {
            width = static_cast<uint32_t>(item.mCrop.width());
            height = static_cast<uint32_t>(item.mCrop.height());
        } else if (activeSize.width > 0 && activeSize.height > 0) {
            width = static_cast<uint32_t>(activeSize.width);
            height = static_cast<uint32_t>(activeSize.height);
        }

        feas_frame_info info{};
        info.producer_id = kPidPrefix | static_cast<uint64_t>(localProducerId);
        info.frame_number = item.mFrameNumber;
        info.fence_fd = (item.mFence != nullptr) ? item.mFence->get() : -1;
        info.width = width;
        info.height = height;
        info.api = static_cast<int32_t>(item.mApi);

        if (::ioctl(fd, static_cast<unsigned long>(event), &info) < 0 && errno == EPERM) {
            mDeniedSeq.store(sessionSeq, std::memory_order_relaxed);
        }
    }

private:
    FeasClient() = default;

#if defined(__BIONIC__)
    struct PropReadResult {
        uint32_t seq = 0U;
        uint32_t serial = 0U;
    };

    static void onPropRead(void* cookie, const char* /*name*/, const char* value, uint32_t serial) {
        auto* out = static_cast<PropReadResult*>(cookie);
        out->serial = serial;
        uint32_t parsed = 0U;
        if (value != nullptr && value[0] != '\0' &&
            ::android::base::ParseUint<uint32_t>(value, &parsed)) {
            out->seq = parsed;
        } else {
            out->seq = 0U;
        }
    }

    void refreshSessionSeq(const prop_info* pi) {
        std::lock_guard<std::mutex> lock(mMutex);
        const uint32_t curSerial = __system_property_serial(pi);
        if (curSerial == mPropSerial.load(std::memory_order_relaxed)) {
            return;
        }
        PropReadResult res{};
        __system_property_read_callback(pi, &FeasClient::onPropRead, &res);
        mSessionSeq.store(res.seq, std::memory_order_relaxed);
        mPropSerial.store(res.serial, std::memory_order_release);
    }
#endif

    int ensureDeviceOpened(uint32_t sessionSeq) {
        std::lock_guard<std::mutex> lock(mMutex);
        int fd = mFd.load(std::memory_order_relaxed);
        if (fd >= 0) {
            return fd;
        }
        if (mFailedOpenSeq == sessionSeq ||
            mDeniedSeq.load(std::memory_order_relaxed) == sessionSeq) {
            return -1;
        }
        fd = TEMP_FAILURE_RETRY(::open(kFeasDevPath, O_RDWR | O_CLOEXEC));
        if (fd < 0) {
            if (errno == EPERM || errno == EACCES) {
                mDeniedSeq.store(sessionSeq, std::memory_order_relaxed);
            }
            mFailedOpenSeq = sessionSeq;
            return -1;
        }
        mFd.store(fd, std::memory_order_release);
        return fd;
    }

    std::mutex mMutex;
#if defined(__BIONIC__)
    std::atomic<const prop_info*> mPropInfo{nullptr};
    std::atomic<uint32_t> mAreaSerial{std::numeric_limits<uint32_t>::max()};
    std::atomic<uint32_t> mPropSerial{std::numeric_limits<uint32_t>::max()};
    std::atomic<uint32_t> mSessionSeq{0U};
#endif
    std::atomic<uint32_t> mDeniedSeq{0U};
    std::atomic<int> mFd{-1};
    uint32_t mFailedOpenSeq = 0U;
};

} // namespace android::feas
#endif
