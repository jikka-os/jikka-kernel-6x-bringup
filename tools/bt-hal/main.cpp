#include <aidl/android/hardware/bluetooth/BnBluetoothHci.h>
#include <aidl/android/hardware/bluetooth/IBluetoothHciCallbacks.h>
#include <aidl/android/hardware/bluetooth/Status.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <log/log.h>

#include <atomic>
#include <cerrno>
#include <cstring>
#include <mutex>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <thread>
#include <unistd.h>
#include <vector>

#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31
#endif
#define BTPROTO_HCI 1
#define HCI_CHANNEL_USER 1
#define HCIDEVDOWN _IOW('H', 202, int)

struct sockaddr_hci {
    sa_family_t hci_family;
    unsigned short hci_dev;
    unsigned short hci_channel;
};

#undef LOG_TAG
#define LOG_TAG "android.hardware.bluetooth-service.jikka"

using aidl::android::hardware::bluetooth::BnBluetoothHci;
using aidl::android::hardware::bluetooth::IBluetoothHciCallbacks;
using aidl::android::hardware::bluetooth::Status;

static int openHciDirect(uint16_t dev_id) {
    char path[64];
    snprintf(path, sizeof(path), "/sys/class/bluetooth/hci%u", dev_id);
    struct stat st;
    for (int i = 0; i < 75; i++) {
        if (stat(path, &st) == 0) break;
        usleep(200000);
    }
    if (stat(path, &st) != 0) {
        ALOGE("%s did not appear", path);
        return -1;
    }

    int fd = ::socket(AF_BLUETOOTH, SOCK_RAW, BTPROTO_HCI);
    if (fd < 0) {
        ALOGE("socket(AF_BLUETOOTH) failed: %s", strerror(errno));
        return -1;
    }

    // Ensure interface is DOWN before binding HCI_CHANNEL_USER
    ::ioctl(fd, HCIDEVDOWN, (unsigned long)dev_id);

    struct sockaddr_hci addr = {};
    addr.hci_family = AF_BLUETOOTH;
    addr.hci_dev = dev_id;
    addr.hci_channel = HCI_CHANNEL_USER;

    for (int i = 0; i < 20; i++) {
        if (::bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0) {
            ALOGI("Bound hci%u via HCI_CHANNEL_USER fd=%d", dev_id, fd);
            return fd;
        }
        if (errno == EBUSY) {
            ::ioctl(fd, HCIDEVDOWN, (unsigned long)dev_id);
            usleep(100000);
            continue;
        }
        ALOGE("bind(HCI_CHANNEL_USER hci%u) failed: %s", dev_id, strerror(errno));
        break;
    }
    ::close(fd);
    return -1;
}

class JikkaBluetoothHci : public BnBluetoothHci {
public:
    JikkaBluetoothHci() = default;
    ~JikkaBluetoothHci() override { closeInternal(); }

    ndk::ScopedAStatus initialize(
            const std::shared_ptr<IBluetoothHciCallbacks>& cb) override {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!cb) return ndk::ScopedAStatus::fromServiceSpecificError(EINVAL);
        if (mFd >= 0) closeUnlocked();

        mFd = openHciDirect(0);
        if (mFd < 0) {
            ALOGE("Failed to open hci0 via HCI_CHANNEL_USER (errno=%d)", errno);
            cb->initializationComplete(Status::UNABLE_TO_OPEN_INTERFACE);
            return ndk::ScopedAStatus::ok();
        }
        ALOGI("Opened hci0 HCI_CHANNEL_USER fd=%d", mFd);

        mCb = cb;
        mRunning.store(true);
        mReader = std::thread(&JikkaBluetoothHci::readerLoop, this);

        mDeathRecipient = ndk::ScopedAIBinder_DeathRecipient(
                AIBinder_DeathRecipient_new(&JikkaBluetoothHci::onClientDied));
        AIBinder_linkToDeath(cb->asBinder().get(), mDeathRecipient.get(), this);

        cb->initializationComplete(Status::SUCCESS);
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus sendHciCommand(const std::vector<uint8_t>& pkt) override {
        return sendPacket(0x01, pkt);
    }

    ndk::ScopedAStatus sendAclData(const std::vector<uint8_t>& pkt) override {
        return sendPacket(0x02, pkt);
    }

    ndk::ScopedAStatus sendScoData(const std::vector<uint8_t>& pkt) override {
        return sendPacket(0x03, pkt);
    }

    ndk::ScopedAStatus sendIsoData(const std::vector<uint8_t>& pkt) override {
        return sendPacket(0x05, pkt);
    }

    ndk::ScopedAStatus close() override {
        closeInternal();
        return ndk::ScopedAStatus::ok();
    }

private:
    static void onClientDied(void* cookie) {
        ALOGW("Bluetooth HAL client died, closing hci0");
        static_cast<JikkaBluetoothHci*>(cookie)->closeInternal();
    }

    ndk::ScopedAStatus sendPacket(uint8_t type, const std::vector<uint8_t>& pkt) {
        std::lock_guard<std::mutex> lock(mWriteMutex);
        int fd = mFd;
        if (fd < 0) {
            return ndk::ScopedAStatus::fromServiceSpecificError(ENODEV);
        }
        struct iovec iov[2] = {
            { &type, 1 },
            { const_cast<uint8_t*>(pkt.data()), pkt.size() },
        };
        ssize_t n = TEMP_FAILURE_RETRY(::writev(fd, iov, 2));
        if (n < 0) {
            ALOGE("writev(type=0x%02x, len=%zu) failed: %s",
                  type, pkt.size(), strerror(errno));
        }
        return ndk::ScopedAStatus::ok();
    }

    void readerLoop() {
        std::vector<uint8_t> buf(4096);
        while (mRunning.load()) {
            int fd = mFd;
            if (fd < 0) break;
            struct pollfd pfd = { fd, POLLIN, 0 };
            int r = ::poll(&pfd, 1, 200);
            if (r < 0) {
                if (errno == EINTR) continue;
                ALOGE("poll(hci0) failed: %s", strerror(errno));
                break;
            }
            if (r == 0) continue;
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                ALOGW("hci0 poll revents=0x%x", pfd.revents);
                break;
            }
            ssize_t n = ::read(fd, buf.data(), buf.size());
            if (n <= 1) {
                if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
                break;
            }
            uint8_t type = buf[0];
            std::vector<uint8_t> payload(buf.begin() + 1, buf.begin() + n);
            auto cb = mCb;
            if (!cb) continue;
            switch (type) {
                case 0x04: cb->hciEventReceived(payload); break;
                case 0x02: cb->aclDataReceived(payload); break;
                case 0x03: cb->scoDataReceived(payload); break;
                case 0x05: cb->isoDataReceived(payload); break;
                default:
                    ALOGW("Unknown HCI packet type 0x%02x len=%zd", type, n);
                    break;
            }
        }
        ALOGI("hci0 readerLoop exiting");
    }

    void closeInternal() {
        std::lock_guard<std::mutex> lock(mMutex);
        closeUnlocked();
    }

    void closeUnlocked() {
        mRunning.store(false);
        int fd = mFd;
        mFd = -1;
        if (fd >= 0) {
            ::close(fd);
        }
        if (mReader.joinable()) {
            mReader.join();
        }
        mCb.reset();
    }

    std::mutex mMutex;
    std::mutex mWriteMutex;
    std::atomic<bool> mRunning{false};
    int mFd{-1};
    std::shared_ptr<IBluetoothHciCallbacks> mCb;
    std::thread mReader;
    ndk::ScopedAIBinder_DeathRecipient mDeathRecipient;
};

int main() {
    ALOGI("Starting JikkaOS Bluetooth AIDL HAL (HCI_CHANNEL_USER on hci0)");
    ABinderProcess_setThreadPoolMaxThreadCount(2);
    auto service = ndk::SharedRefBase::make<JikkaBluetoothHci>();
    const std::string instance = std::string(JikkaBluetoothHci::descriptor) + "/default";
    binder_status_t status = AServiceManager_addService(service->asBinder().get(), instance.c_str());
    if (status != STATUS_OK) {
        ALOGE("Failed to register %s: %d", instance.c_str(), status);
        return 1;
    }
    ALOGI("Registered %s", instance.c_str());
    ABinderProcess_joinThreadPool();
    return 0;
}
