#pragma once

#include <atomic>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace rakazo {

struct DeviceBridgeStatus {
    std::string state = "disabled";  // disabled | pairing | connecting | connected | error
    bool connected = false;
    int active_jobs = 0;
    std::string device_id;
    std::string device_name;
    std::string error;
};

class UserDeviceBridge {
public:
    using StatusCallback = std::function<void(const DeviceBridgeStatus &)>;
    using PairedCallback = std::function<void(const std::string &device_id,
                                              const std::string &device_token,
                                              const std::string &user_id,
                                              const std::string &server_url,
                                              const std::string &device_name)>;
    using ClearedCallback = std::function<void()>;

    UserDeviceBridge(std::string computer_root,
                     size_t max_file_bytes,
                     StatusCallback on_status,
                     PairedCallback on_paired,
                     ClearedCallback on_cleared);
    ~UserDeviceBridge();

    void start();
    void shutdown();

    void configure(bool enabled,
                   const std::string &server_url,
                   const std::string &session_token,
                   const std::string &user_id,
                   const std::string &device_id,
                   const std::string &device_token,
                   const std::string &device_name,
                   bool force_reconnect = false);

    void revoke_and_disable(const std::string &server_url, const std::string &device_token);

    static std::string default_device_name();
    static bool is_secure_device_origin(const std::string &server_url);

private:
    struct ActiveCall {
        std::atomic<bool> cancelled{false};
        std::string bot_id;
        std::string run_id;
        std::atomic<pid_t> pid{-1};
    };

    void loop();
    void emit_status(const std::string &state, bool connected, const std::string &error);
    void wake_io();
    void cancel_all_calls_locked();
    bool pair_device(const std::string &server_url,
                     const std::string &session_token,
                     const std::string &device_name,
                     std::string &out_dev_id,
                     std::string &out_user_id,
                     std::string &out_dev_token,
                     std::string &out_err);

    std::string computer_root_;
    size_t max_file_bytes_;
    StatusCallback on_status_;
    PairedCallback on_paired_;
    ClearedCallback on_cleared_;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::atomic<bool> stop_{false};
    std::atomic<uint64_t> epoch_{0};

    bool enabled_ = false;
    std::string server_url_;
    std::string session_token_;
    std::string user_id_;
    std::string device_id_;
    std::string device_token_;
    std::string device_name_;

    int wake_pipe_[2] = {-1, -1};
    std::map<std::string, std::shared_ptr<ActiveCall>> active_calls_;
    std::thread thread_;
    bool started_ = false;
};

}  // namespace rakazo
