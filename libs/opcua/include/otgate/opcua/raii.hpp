// RAII over open62541's C types.
//
// open62541 hands back allocated `UA_Variant`s, `UA_NodeId`s and
// `UA_BrowseResponse`s that must each be `UA_clear`ed on every path, including
// every early return. There are a lot of early returns in a driver - a bad
// status, an unexpected type, a short array - and remembering the cleanup on
// each is exactly the kind of discipline that holds for a week.
//
// ASan is the gate that will notice, and it already caught a leak in step 4. So
// rather than rely on the discipline, one owning type per shape:
//
//     UaVariant value;
//     if (const auto status = UA_Client_readValueAttribute(client, id, value.get());
//         status != UA_STATUSCODE_GOOD) {
//         return fromUaStatus(status);   // value cleans itself up
//     }
//
// Each holder is move-only. Copying a UA_Variant means a deep copy, which is
// never what an accidental copy intended.
//
// WHY THE TYPE INDEX AND NOT THE _init/_clear FUNCTIONS. The obvious template
// is `UaHolder<UA_NodeId, UA_NodeId_init, UA_NodeId_clear>`, and it compiles -
// but those per-type helpers are `static UA_INLINE` in open62541's headers, so
// they have INTERNAL linkage, and a template instantiated with an
// internal-linkage argument has internal linkage too. The result is that every
// function returning one becomes internal, and gcc then reports each as
// "defined but not used" under -Werror. The generic `UA_init` / `UA_clear`
// take a `const UA_DataType*` instead, and `UA_TYPES` is an exported array, so
// the instantiation keeps external linkage. Found by the compiler, recorded
// here so it is not "simplified" back.
//
// Shared with the northbound server in step 8 deliberately: the client and the
// server must not be able to disagree about a type mapping, and they cannot if
// there is only one of it.

#ifndef OTGATE_OPCUA_RAII_HPP
#define OTGATE_OPCUA_RAII_HPP

#include <open62541/types.h>
#include <open62541/types_generated.h>

#include <cstdint>

namespace otgate::opcua {

/// One owning wrapper for any UA type, identified by its index into `UA_TYPES`.
template <typename T, std::uint32_t TypeIndex>
class UaHolder {
public:
    UaHolder() noexcept { UA_init(&value_, type()); }
    ~UaHolder() { UA_clear(&value_, type()); }

    UaHolder(const UaHolder&) = delete;
    UaHolder& operator=(const UaHolder&) = delete;

    UaHolder(UaHolder&& other) noexcept : value_(other.value_) {
        // The moved-from holder must be left in a state its destructor can
        // safely clear - not a copy of what we just took, or the same memory is
        // freed twice.
        UA_init(&other.value_, type());
    }

    UaHolder& operator=(UaHolder&& other) noexcept {
        if (this != &other) {
            UA_clear(&value_, type());
            value_ = other.value_;
            UA_init(&other.value_, type());
        }
        return *this;
    }

    /// For passing as an out-parameter. The holder owns whatever the call
    /// writes here.
    [[nodiscard]] T* get() noexcept { return &value_; }
    [[nodiscard]] const T* get() const noexcept { return &value_; }

    [[nodiscard]] T& operator*() noexcept { return value_; }
    [[nodiscard]] const T& operator*() const noexcept { return value_; }
    [[nodiscard]] T* operator->() noexcept { return &value_; }
    [[nodiscard]] const T* operator->() const noexcept { return &value_; }

    /// Take ownership of a value open62541 returned BY VALUE, clearing whatever
    /// was held. Needed because the API fills out-parameters in some places and
    /// returns structs in others.
    void adopt(const T& raw) noexcept {
        UA_clear(&value_, type());
        value_ = raw;
    }

    /// Give the value up to a caller that will clear it itself - notably when
    /// handing it to an open62541 call that takes ownership.
    [[nodiscard]] T release() noexcept {
        T taken = value_;
        UA_init(&value_, type());
        return taken;
    }

private:
    [[nodiscard]] static const UA_DataType* type() noexcept {
        return &UA_TYPES[TypeIndex];
    }

    T value_{};
};

using UaVariant = UaHolder<UA_Variant, UA_TYPES_VARIANT>;
using UaNodeId = UaHolder<UA_NodeId, UA_TYPES_NODEID>;
using UaExpandedNodeId = UaHolder<UA_ExpandedNodeId, UA_TYPES_EXPANDEDNODEID>;
using UaQualifiedName = UaHolder<UA_QualifiedName, UA_TYPES_QUALIFIEDNAME>;
using UaLocalizedText = UaHolder<UA_LocalizedText, UA_TYPES_LOCALIZEDTEXT>;
using UaDataValue = UaHolder<UA_DataValue, UA_TYPES_DATAVALUE>;
using UaString = UaHolder<UA_String, UA_TYPES_STRING>;
using UaByteString = UaHolder<UA_ByteString, UA_TYPES_BYTESTRING>;

}  // namespace otgate::opcua

#endif  // OTGATE_OPCUA_RAII_HPP
