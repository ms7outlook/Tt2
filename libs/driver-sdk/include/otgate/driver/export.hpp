// OTGATE_DRIVER_EXPORT - generates the C shim for a C++ driver.
//
// A driver module's entire boundary code is one line:
//
//     OTGATE_DRIVER_EXPORT(my::ModbusDriver)
//
// which emits the extern "C" entry point, the vtable, and the translation
// between abi.h and IDriver. A driver author never writes a cast, never frees
// anything, and never sees otgate_value.
//
// Three things the shim guarantees that hand-written boundary code reliably
// gets wrong:
//
//   1. NOTHING ESCAPES AS AN EXCEPTION. Every entry is wrapped in a catch-all
//      that converts to a Bad status. Unwinding through a C frame is undefined
//      behaviour, and several stacks in the driver inventory throw -
//      open62541pp and the ODBC wrappers both do.
//
//   2. THE OUT LIFETIME RULE IS HONOURED. Per-instance storage backs every
//      returned string, so a browse page or a read result stays valid until the
//      next call, as abi.h requires. A naive shim returns views into a local
//      vector and works perfectly until the optimiser stops keeping it alive.
//
//   3. THE DESCRIPTOR MATCHES info(). Capabilities in the descriptor are taken
//      from a default-constructed instance's own info(), so a driver cannot
//      advertise one set to the loader and another to the Connector.
//
// Two requirements this places on a driver class:
//
//   - It must be DEFAULT-CONSTRUCTIBLE, and that constructor must be cheap and
//     free of side effects: the shim builds one instance purely to read its
//     identity, before anything has asked to connect. Open sockets in
//     connect(), not in the constructor.
//   - OTGATE_DRIVER_EXPORT must be invoked at GLOBAL SCOPE, because it defines
//     the extern "C" entry point. Pass a fully-qualified type name.

#ifndef OTGATE_DRIVER_EXPORT_HPP
#define OTGATE_DRIVER_EXPORT_HPP

#include <cstdint>
#include <exception>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "otgate/driver/abi.h"
#include "otgate/driver/abi_convert.hpp"
#include "otgate/driver/driver.hpp"

namespace otgate::driver::detail {

/// One hosted C++ driver plus the storage its ABI results borrow from.
///
/// This is what otgate_driver_handle actually points at. The host only ever
/// sees it as an opaque pointer.
template<typename T>
struct Hosted {
    T driver;

    // Backing stores for the OUT lifetime rule, one per result kind so that a
    // read does not invalidate the browse page the host is still walking.
    std::string statusDetail;
    std::string writeStatusDetail;
    abi::BrowsePageStorage browsePage;
    abi::ValueStorage readValues;
    abi::ValueStorage callbackValues;
    std::vector<otgate_status> writeStatuses;
    std::vector<std::string> writeDetails;

    /// Kept alive for as long as the subscription, because the host's C
    /// callback is invoked through it.
    otgate_data_callback dataCallback{nullptr};
    void* dataUserData{nullptr};
    otgate_state_callback stateCallback{nullptr};
    void* stateUserData{nullptr};
};

/// Convert whatever a driver body did into an otgate_status, turning an
/// exception into a Bad code rather than letting it cross into C.
template<typename Fn>
[[nodiscard]] otgate_status guard(std::string& detailStore, Fn&& body) {
    try {
        return abi::fromStatus(std::forward<Fn>(body)(), detailStore);
    } catch (const std::bad_alloc&) {
        return abi::fromStatus(
            Status{StatusCode::BadOutOfMemory, "driver: out of memory"}, detailStore);
    } catch (const std::exception& error) {
        return abi::fromStatus(Status{StatusCode::BadInternalError,
                                      std::string{"driver threw: "} + error.what()},
                               detailStore);
    } catch (...) {
        return abi::fromStatus(
            Status{StatusCode::BadInternalError, "driver threw a non-exception"},
            detailStore);
    }
}

}  // namespace otgate::driver::detail

// ---------------------------------------------------------------------------
// The macro
// ---------------------------------------------------------------------------

#define OTGATE_DRIVER_EXPORT(DriverType)                                                 \
    namespace {                                                                          \
    using OtgateHosted_ = ::otgate::driver::detail::Hosted<DriverType>;                  \
                                                                                         \
    [[nodiscard]] OtgateHosted_* otgateSelf_(otgate_driver_handle handle) noexcept {     \
        return reinterpret_cast<OtgateHosted_*>(handle);                                 \
    }                                                                                    \
                                                                                         \
    otgate_driver_handle otgateCreate_() {                                               \
        try {                                                                            \
            return reinterpret_cast<otgate_driver_handle>(new OtgateHosted_{});          \
        } catch (...) {                                                                  \
            /* A null handle is how the loader learns construction failed; it   */       \
            /* must never see an exception. */                                           \
            return nullptr;                                                              \
        }                                                                                \
    }                                                                                    \
                                                                                         \
    void otgateDestroy_(otgate_driver_handle handle) {                                   \
        /* Best effort: a throwing destructor here would cross into C. */                \
        try {                                                                            \
            /* NOLINTNEXTLINE(cppcoreguidelines-owning-memory) - the C ABI    */         \
            /* hands out an opaque void*; a smart pointer cannot cross it.    */         \
            delete otgateSelf_(handle);                                                  \
        } catch (...) {                                                                  \
        }                                                                                \
    }                                                                                    \
                                                                                         \
    otgate_status otgateConnect_(otgate_driver_handle handle,                            \
                                 const otgate_connection_config* config) {               \
        auto* self = otgateSelf_(handle);                                                \
        return ::otgate::driver::detail::guard(self->statusDetail, [&] {                 \
            return self->driver.connect(::otgate::driver::abi::decode(*config));         \
        });                                                                              \
    }                                                                                    \
                                                                                         \
    otgate_status otgateDisconnect_(otgate_driver_handle handle) {                       \
        auto* self = otgateSelf_(handle);                                                \
        return ::otgate::driver::detail::guard(                                          \
            self->statusDetail, [&] { return self->driver.disconnect(); });              \
    }                                                                                    \
                                                                                         \
    otgate_connection_state otgateState_(otgate_driver_handle handle) {                  \
        return ::otgate::driver::abi::fromConnectionState(                               \
            otgateSelf_(handle)->driver.state());                                        \
    }                                                                                    \
                                                                                         \
    otgate_status otgateBrowse_(otgate_driver_handle handle,                             \
                                const otgate_node_ref* parent, otgate_str cursor,        \
                                otgate_browse_page* out) {                               \
        auto* self = otgateSelf_(handle);                                                \
        return ::otgate::driver::detail::guard(self->statusDetail, [&] {                 \
            const auto parentRef = parent == nullptr                                     \
                                       ? ::otgate::driver::NodeRef{}                     \
                                       : ::otgate::driver::abi::decode(*parent);         \
            auto page =                                                                  \
                self->driver.browse(parentRef, ::otgate::driver::abi::toString(cursor)); \
            if (!page) {                                                                 \
                return page.status();                                                    \
            }                                                                            \
            *out = self->browsePage.encode(*page);                                       \
            return ::otgate::Status::ok();                                               \
        });                                                                              \
    }                                                                                    \
                                                                                         \
    otgate_status otgateRead_(otgate_driver_handle handle, const otgate_node_ref* nodes, \
                              size_t count, otgate_vqt* out) {                           \
        auto* self = otgateSelf_(handle);                                                \
        return ::otgate::driver::detail::guard(self->statusDetail, [&] {                 \
            std::vector<::otgate::driver::NodeRef> refs;                                 \
            refs.reserve(count);                                                         \
            for (size_t i = 0; i < count; ++i) {                                         \
                refs.push_back(::otgate::driver::abi::decode(nodes[i]));                 \
            }                                                                            \
            auto values = self->driver.read(refs);                                       \
            if (!values) {                                                               \
                return values.status();                                                  \
            }                                                                            \
            /* The interface promises one VQT per node, in order. A driver that */       \
            /* breaks that would shift every value onto the wrong tag, so it is  */      \
            /* refused here rather than published. */                                    \
            if (values->size() != count) {                                               \
                return ::otgate::Status{                                                 \
                    ::otgate::StatusCode::BadInternalError,                              \
                    "driver returned " + std::to_string(values->size()) +                \
                        " values for " + std::to_string(count) + " nodes"};              \
            }                                                                            \
            self->readValues.clear();                                                    \
            for (size_t i = 0; i < count; ++i) {                                         \
                out[i] = self->readValues.encode((*values)[i]);                          \
            }                                                                            \
            return ::otgate::Status::ok();                                               \
        });                                                                              \
    }                                                                                    \
                                                                                         \
    otgate_status otgateWrite_(otgate_driver_handle handle,                              \
                               const otgate_write_request* requests, size_t count,       \
                               otgate_status* out) {                                     \
        auto* self = otgateSelf_(handle);                                                \
        return ::otgate::driver::detail::guard(self->statusDetail, [&] {                 \
            std::vector<::otgate::driver::WriteRequest> decoded;                         \
            decoded.reserve(count);                                                      \
            for (size_t i = 0; i < count; ++i) {                                         \
                decoded.push_back(::otgate::driver::WriteRequest{                        \
                    ::otgate::driver::abi::decode(requests[i].node),                     \
                    ::otgate::driver::abi::decode(requests[i].value)});                  \
            }                                                                            \
            auto statuses = self->driver.write(decoded);                                 \
            if (!statuses) {                                                             \
                return statuses.status();                                                \
            }                                                                            \
            if (statuses->size() != count) {                                             \
                return ::otgate::Status{                                                 \
                    ::otgate::StatusCode::BadInternalError,                              \
                    "driver returned " + std::to_string(statuses->size()) +              \
                        " statuses for " + std::to_string(count) + " writes"};           \
            }                                                                            \
            /* One detail string per request, sized up front: growing the vector */      \
            /* while handing out views into it would dangle every earlier one. */        \
            self->writeDetails.assign(count, std::string{});                             \
            for (size_t i = 0; i < count; ++i) {                                         \
                out[i] = ::otgate::driver::abi::fromStatus((*statuses)[i],               \
                                                           self->writeDetails[i]);       \
            }                                                                            \
            return ::otgate::Status::ok();                                               \
        });                                                                              \
    }                                                                                    \
                                                                                         \
    otgate_status otgateSubscribe_(otgate_driver_handle handle,                          \
                                   const otgate_node_ref* nodes, size_t count,           \
                                   const otgate_subscribe_options* options,              \
                                   otgate_data_callback callback, void* userData) {      \
        auto* self = otgateSelf_(handle);                                                \
        return ::otgate::driver::detail::guard(self->statusDetail, [&] {                 \
            std::vector<::otgate::driver::NodeRef> refs;                                 \
            refs.reserve(count);                                                         \
            for (size_t i = 0; i < count; ++i) {                                         \
                refs.push_back(::otgate::driver::abi::decode(nodes[i]));                 \
            }                                                                            \
            self->dataCallback = callback;                                               \
            self->dataUserData = userData;                                               \
                                                                                         \
            auto bridge = [self](std::span<const ::otgate::driver::NodeRef> changed,     \
                                 std::span<const ::otgate::VQT> values) {                \
                if (self->dataCallback == nullptr) {                                     \
                    return;                                                              \
                }                                                                        \
                self->callbackValues.clear();                                            \
                const auto encodedNodes = self->callbackValues.encodeNodes(changed);     \
                const auto encodedValues = self->callbackValues.encodeBatch(values);     \
                self->dataCallback(self->dataUserData, encodedNodes.data(),              \
                                   encodedValues.data(), encodedValues.size());          \
            };                                                                           \
            return self->driver.subscribe(refs, ::otgate::driver::abi::decode(*options), \
                                          bridge);                                       \
        });                                                                              \
    }                                                                                    \
                                                                                         \
    otgate_status otgateUnsubscribeAll_(otgate_driver_handle handle) {                   \
        auto* self = otgateSelf_(handle);                                                \
        return ::otgate::driver::detail::guard(self->statusDetail, [&] {                 \
            const auto status = self->driver.unsubscribeAll();                           \
            self->dataCallback = nullptr;                                                \
            self->dataUserData = nullptr;                                                \
            return status;                                                               \
        });                                                                              \
    }                                                                                    \
                                                                                         \
    otgate_status otgateSetStateCallback_(otgate_driver_handle handle,                   \
                                          otgate_state_callback callback,                \
                                          void* userData) {                              \
        auto* self = otgateSelf_(handle);                                                \
        return ::otgate::driver::detail::guard(self->statusDetail, [&] {                 \
            self->stateCallback = callback;                                              \
            self->stateUserData = userData;                                              \
            return self->driver.setStateCallback(                                        \
                [self](::otgate::driver::ConnectionState next,                           \
                       const ::otgate::Status& reason) {                                 \
                    if (self->stateCallback == nullptr) {                                \
                        return;                                                          \
                    }                                                                    \
                    const auto detail = reason.detail();                                 \
                    self->stateCallback(                                                 \
                        self->stateUserData,                                             \
                        ::otgate::driver::abi::fromConnectionState(next),                \
                        static_cast<uint32_t>(reason.code()),                            \
                        otgate_str{detail.data(), detail.size()});                       \
                });                                                                      \
        });                                                                              \
    }                                                                                    \
                                                                                         \
    void otgateReleaseBrowsePage_(otgate_driver_handle handle) {                         \
        otgateSelf_(handle)->browsePage.clear();                                         \
    }                                                                                    \
                                                                                         \
    otgate_status otgateService_(otgate_driver_handle handle, uint32_t budgetMs) {       \
        auto* self = otgateSelf_(handle);                                                \
        return ::otgate::driver::detail::guard(self->statusDetail, [&] {                 \
            return self->driver.service(::std::chrono::milliseconds{budgetMs});          \
        });                                                                              \
    }                                                                                    \
                                                                                         \
    const otgate_driver_vtable kOtgateVtable_ = {                                        \
        sizeof(otgate_driver_vtable),                                                    \
        &otgateCreate_,                                                                  \
        &otgateDestroy_,                                                                 \
        &otgateConnect_,                                                                 \
        &otgateDisconnect_,                                                              \
        &otgateState_,                                                                   \
        &otgateBrowse_,                                                                  \
        &otgateRead_,                                                                    \
        &otgateWrite_,                                                                   \
        &otgateSubscribe_,                                                               \
        &otgateUnsubscribeAll_,                                                          \
        &otgateSetStateCallback_,                                                        \
        &otgateReleaseBrowsePage_,                                                       \
        &otgateService_,                                                                 \
    };                                                                                   \
                                                                                         \
    /* Identity read from a real instance's own info(), so the descriptor and   */       \
    /* the Connector cannot be told different capabilities. */                           \
    const ::otgate::driver::DriverInfo& otgateInfo_() {                                  \
        static const ::otgate::driver::DriverInfo kInfo = DriverType{}.info();           \
        return kInfo;                                                                    \
    }                                                                                    \
    }                                                                                    \
                                                                                         \
    extern "C" const otgate_driver_descriptor* otgate_driver_entry(void) {               \
        static const otgate_driver_descriptor kDescriptor = {                            \
            OTGATE_DRIVER_ABI_VERSION,     otgateInfo_().capabilities.toBits(),          \
            otgateInfo_().id.c_str(),      otgateInfo_().name.c_str(),                   \
            otgateInfo_().version.c_str(), &kOtgateVtable_,                              \
        };                                                                               \
        return &kDescriptor;                                                             \
    }

#endif  // OTGATE_DRIVER_EXPORT_HPP
