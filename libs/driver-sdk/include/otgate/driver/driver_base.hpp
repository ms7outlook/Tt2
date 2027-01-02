// DriverBase - what a driver actually derives from.
//
// Everything here is bookkeeping that every driver would otherwise repeat, and
// repeat slightly differently:
//
//   - the connection state as an atomic, because state() is the one method the
//     host may call from another thread (see the threading contract in
//     driver.hpp) while the datasource thread is mid-connect;
//   - fanning a state change out to the host's callback and the atomic
//     together, so the two cannot disagree;
//   - info() assembled from the static identity a driver declares once.
//
// Deriving from DriverBase is not mandatory - IDriver is the contract - but a
// driver that does not will reimplement these and get the state atomic wrong.

#ifndef OTGATE_DRIVER_DRIVER_BASE_HPP
#define OTGATE_DRIVER_DRIVER_BASE_HPP

#include <atomic>
#include <mutex>
#include <string>
#include <utility>

#include "otgate/driver/driver.hpp"

namespace otgate::driver {

class DriverBase : public IDriver {
public:
    /// @p info is the driver's fixed identity: id, name, version and the
    /// capabilities it promises. Declared once, in the constructor, so it
    /// cannot drift between info() and the exported descriptor - the macro in
    /// export.hpp reads the same values.
    explicit DriverBase(DriverInfo info) : info_(std::move(info)) {}

    [[nodiscard]] DriverInfo info() const override { return info_; }

    [[nodiscard]] ConnectionState state() const noexcept override {
        return state_.load(std::memory_order_acquire);
    }

    [[nodiscard]] Status setStateCallback(StateCallback callback) override {
        const std::lock_guard lock{callbackMutex_};
        stateCallback_ = std::move(callback);
        return Status::ok();
    }

protected:
    [[nodiscard]] const DriverCapabilities& capabilities() const noexcept {
        return info_.capabilities;
    }

    /// Publish a state change: update the atomic, then notify the host.
    ///
    /// In that order, so a host woken by the callback and immediately calling
    /// state() sees the new value rather than the old one.
    void setState(ConnectionState next, const Status& reason = Status::ok()) {
        state_.store(next, std::memory_order_release);

        StateCallback callback;
        {
            const std::lock_guard lock{callbackMutex_};
            callback = stateCallback_;
        }
        // Invoked outside the lock: the host's handler may call back into this
        // driver, and holding the lock across it would deadlock the first time
        // a Connector reacted to a fault by disconnecting.
        if (callback) {
            callback(next, reason);
        }
    }

    /// Guard for the capability-gated methods: a driver's own override can
    /// start with `if (auto s = requireConnected(); !s) return s;` rather than
    /// each inventing its own message.
    [[nodiscard]] Status requireConnected() const {
        switch (state()) {
            case ConnectionState::Connected: return Status::ok();
            case ConnectionState::Connecting:
            case ConnectionState::Reconnecting:
                return Status{StatusCode::BadNotConnected,
                              info_.id + ": still establishing the connection"};
            case ConnectionState::Faulted:
                return Status{StatusCode::BadNoCommunication, info_.id + ": faulted"};
            case ConnectionState::Disconnected: break;
        }
        return Status{StatusCode::BadNotConnected, info_.id + ": not connected"};
    }

private:
    DriverInfo info_;
    std::atomic<ConnectionState> state_{ConnectionState::Disconnected};

    mutable std::mutex callbackMutex_;
    StateCallback stateCallback_;
};

}  // namespace otgate::driver

#endif  // OTGATE_DRIVER_DRIVER_BASE_HPP
