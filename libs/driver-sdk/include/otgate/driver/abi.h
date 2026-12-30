/*
 * otgate driver ABI - the plugin boundary.
 *
 * THIS IS THE ONLY HEADER A DRIVER MUST MATCH. It is plain C99 on purpose.
 *
 * Why not the C++ IDriver directly: a C++ abstract class whose signatures name
 * std::string, std::vector or std::span is not ABI-stable across a dlopen
 * boundary. Those types' layouts differ between libstdc++ and libc++, between
 * _GLIBCXX_USE_CXX11_ABI settings, and between debug and release standard
 * libraries. A driver built with a different toolchain would not fail to load -
 * it would load and then corrupt memory, which is the worst failure mode
 * available. Everything crossing this boundary is therefore a POD struct, an
 * opaque handle, or a function pointer.
 *
 * Driver authors do not write against this file. They derive from
 * otgate::driver::DriverBase (driver_base.hpp) and write one macro,
 * OTGATE_DRIVER_EXPORT, which generates the C shim. This header is what makes
 * that shim safe, and what a non-C++ or differently-compiled driver would
 * target.
 *
 * TWO LIFETIME RULES COVER EVERY POINTER HERE. Nothing transfers ownership
 * except create/destroy.
 *
 *   IN  - arguments the host passes to the driver are borrowed for the duration
 *         of that call only. A driver that needs to keep an address copies it.
 *
 *   OUT - data the driver hands back (a browse page's strings, a read's string
 *         values, a status detail) stays valid until THE NEXT CALL on the same
 *         instance, or until release_browse_page for a browse page. The host
 *         must therefore consume or copy a result before it calls again.
 *
 * The OUT rule is what makes a C ABI tolerable without an allocator contract or
 * a free_* callback for every type: the driver keeps the backing store in its
 * own instance and overwrites it on the next call. It is safe precisely because
 * of the threading contract in driver.hpp - one host thread per instance - so
 * "the next call" is unambiguous. A driver must not rely on the host calling
 * release_browse_page before the next browse; that entry point exists to let a
 * driver free early, not to sequence correctness.
 *
 * Callback arguments are IN: valid for the duration of the callback only.
 *
 * Copyright The otgate authors. SPDX-License-Identifier: Apache-2.0
 */

#ifndef OTGATE_DRIVER_ABI_H
#define OTGATE_DRIVER_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------------
 * Versioning
 * ------------------------------------------------------------------------ */

/*
 * Bumped ONLY for a change that breaks binary compatibility: reordering or
 * removing a struct field, changing a function-pointer signature, or changing
 * the meaning of an existing value. Appending a new function pointer at the END
 * of otgate_driver_vtable while also growing vtable_size is backwards
 * compatible and does NOT bump this - that is what vtable_size is for.
 *
 * The host refuses a mismatched module with a clear status instead of calling
 * into it. That refusal is the entire point of this constant.
 */
#define OTGATE_DRIVER_ABI_VERSION 1u

/* ------------------------------------------------------------------------
 * POD views
 * ------------------------------------------------------------------------ */

/*
 * A borrowed string. NOT null-terminated in general: always use len. Callers
 * may pass data == NULL with len == 0 for "absent".
 */
typedef struct otgate_str {
    const char* data;
    size_t len;
} otgate_str;

/* A borrowed key/value pair, for connection and subscription settings. */
typedef struct otgate_kv {
    otgate_str key;
    otgate_str value;
} otgate_kv;

/*
 * How a driver addresses one node on its endpoint: a Modbus register, an S7 DB
 * offset, an OPC UA NodeId. Opaque to everything above the driver - the
 * Connector stores it verbatim in the SourceItem's `address` property and hands
 * it back unchanged, so the model stays the single source of truth and the
 * gateway never needs to understand a protocol's addressing.
 */
typedef struct otgate_node_ref {
    otgate_str address;

    /*
     * Optional driver-private handle for an already-resolved node. A driver
     * that pays to parse an address (a UA NodeId, an S7 symbol lookup) can
     * cache the parse here when it returns the node from browse(), and the host
     * hands the same value back on later calls. Zero means "not resolved";
     * a driver must always accept a ref with handle == 0 and re-resolve from
     * `address`, because the host may have loaded the address from the database
     * across a restart.
     */
    uint64_t handle;
} otgate_node_ref;

/* ------------------------------------------------------------------------
 * Values
 * ------------------------------------------------------------------------ */

/*
 * Mirrors otgate::DataType. Kept as explicit numbers because this is a wire
 * contract: a value written here by one build is read by another.
 */
typedef enum otgate_data_type {
    OTGATE_DT_NULL = 0,
    OTGATE_DT_BOOLEAN = 1,
    OTGATE_DT_SBYTE = 2,
    OTGATE_DT_BYTE = 3,
    OTGATE_DT_INT16 = 4,
    OTGATE_DT_UINT16 = 5,
    OTGATE_DT_INT32 = 6,
    OTGATE_DT_UINT32 = 7,
    OTGATE_DT_INT64 = 8,
    OTGATE_DT_UINT64 = 9,
    OTGATE_DT_FLOAT = 10,
    OTGATE_DT_DOUBLE = 11,
    OTGATE_DT_STRING = 12,
    OTGATE_DT_DATETIME = 13,
    OTGATE_DT_BYTESTRING = 14,
    OTGATE_DT_TABLE = 15
} otgate_data_type;

/*
 * One value. The declared `type` is authoritative and is kept separate from the
 * storage union: a UInt16 register and an Int32 register both arrive as
 * integer bits, and publishing the wrong one northbound would advertise a tag
 * the device does not have.
 *
 * is_array selects the array view; scalar and array are mutually exclusive.
 */
typedef struct otgate_value {
    otgate_data_type type;
    uint8_t is_array;
    uint8_t reserved_[7]; /* explicit, so the layout does not depend on padding */

    union {
        int64_t i;    /* Boolean, SByte..Int64, DateTime (nanoseconds)   */
        uint64_t u;   /* Byte, UInt16..UInt64; exact, never via double   */
        double d;     /* Float, Double                                   */
        otgate_str s; /* String, ByteString, Table (JSON text)          */
    } scalar;

    /*
     * Array elements, each encoded as a scalar otgate_value of the same `type`.
     * Borrowed for the duration of the call.
     */
    const struct otgate_value* items;
    size_t item_count;
} otgate_value;

/* Value + quality + timestamps. The unit of data in the gateway. */
typedef struct otgate_vqt {
    otgate_value value;

    /* OPC UA StatusCode. 0 is Good. */
    uint32_t quality;
    uint8_t reserved_[4];

    /* Nanoseconds since the Unix epoch; 0 means "no timestamp". */
    int64_t source_time_ns;
    int64_t server_time_ns;
} otgate_vqt;

/* ------------------------------------------------------------------------
 * Capabilities
 * ------------------------------------------------------------------------ */

/*
 * What a driver can actually do. Declared rather than assumed, so the Connector
 * knows whether to subscribe or poll without probing, and so the contract suite
 * can hold a driver to its own claims: a driver advertising SUBSCRIBE that
 * never delivers a callback fails the suite.
 */
enum otgate_capability_bits {
    OTGATE_CAP_BROWSE = 1u << 0,          /* enumerate the endpoint's nodes    */
    OTGATE_CAP_SUBSCRIBE = 1u << 1,       /* push values without being polled  */
    OTGATE_CAP_POLL = 1u << 2,            /* answer read() on demand           */
    OTGATE_CAP_WRITE = 1u << 3,           /* write() reaches the device        */
    OTGATE_CAP_HISTORY_READ = 1u << 4,    /* endpoint stores its own history   */
    OTGATE_CAP_DISCOVERY = 1u << 5,       /* can find endpoints on a network   */
    OTGATE_CAP_STRUCTURED_TYPES = 1u << 6 /* exposes structs, not just scalars */
};

typedef enum otgate_connection_state {
    OTGATE_CONN_DISCONNECTED = 0,
    OTGATE_CONN_CONNECTING = 1,
    OTGATE_CONN_CONNECTED = 2,
    OTGATE_CONN_RECONNECTING = 3,
    OTGATE_CONN_FAULTED = 4
} otgate_connection_state;

/* ------------------------------------------------------------------------
 * Call payloads
 * ------------------------------------------------------------------------ */

typedef struct otgate_connection_config {
    otgate_str endpoint; /* "tcp://10.0.0.5:502", "opc.tcp://host:4840/..."  */
    const otgate_kv* settings;
    size_t setting_count;
    uint32_t timeout_ms;
    uint8_t reserved_[4];
} otgate_connection_config;

/* One node found by browse(). */
typedef struct otgate_browse_entry {
    otgate_node_ref node;
    otgate_str name;       /* display name, one path segment            */
    otgate_data_type type; /* NULL when not a value node or not known   */
    uint8_t has_children;  /* whether browsing it may yield more        */
    uint8_t is_value;      /* whether it can be read as a tag           */
    uint8_t writable;      /* whether the endpoint reports it writable  */
    uint8_t reserved_[5];
} otgate_browse_entry;

/*
 * A page of browse results. `cursor` is opaque to the host and is passed back
 * verbatim to continue; an empty cursor means the listing is complete.
 *
 * Paging is mandatory rather than optional because a Logix tag upload or a UA
 * server browse can return six figures of nodes, and a driver that answers in
 * one allocation will be the thing that kills the Connector.
 */
typedef struct otgate_browse_page {
    const otgate_browse_entry* entries;
    size_t entry_count;
    otgate_str cursor;
} otgate_browse_page;

typedef struct otgate_write_request {
    otgate_node_ref node;
    otgate_value value;
} otgate_write_request;

typedef struct otgate_subscribe_options {
    uint32_t publishing_interval_ms; /* 0 = the driver's own default       */
    uint32_t queue_size;             /* per node, 0 = the driver's default */
    double deadband_absolute;        /* 0 = report every change            */
    uint8_t report_initial_value;    /* deliver current values on subscribe */
    uint8_t reserved_[7];
} otgate_subscribe_options;

/*
 * Delivery of subscribed values. Invoked on the host's datasource thread - see
 * the threading contract in driver.hpp. `nodes` and `values` are parallel
 * arrays of `count` entries, borrowed for the duration of the call.
 */
typedef void (*otgate_data_callback)(void* user_data, const otgate_node_ref* nodes,
                                     const otgate_vqt* values, size_t count);

/*
 * Connection-state changes, so the host can set a Datasource's object state
 * without polling. Invoked on the datasource thread. `detail` may be empty.
 */
typedef void (*otgate_state_callback)(void* user_data, otgate_connection_state state,
                                      uint32_t status, otgate_str detail);

/*
 * How a driver returns an error. `code` is an OPC UA StatusCode; 0 is Good.
 * `detail` is borrowed and must remain valid until the call that produced it
 * returns - in practice a driver stores it in the instance.
 */
typedef struct otgate_status {
    uint32_t code;
    uint8_t reserved_[4];
    otgate_str detail;
} otgate_status;

/* ------------------------------------------------------------------------
 * The vtable
 * ------------------------------------------------------------------------ */

typedef struct otgate_driver_instance otgate_driver_instance;
typedef otgate_driver_instance* otgate_driver_handle;

/*
 * Every function takes the instance handle first. A NULL handle is a host bug,
 * not a recoverable condition, and a driver may assume it never happens.
 *
 * No function in this table may throw, longjmp, or call exit(). A C++ driver
 * gets that guarantee free from OTGATE_DRIVER_EXPORT, which wraps every entry
 * in a catch-all that converts an exception into a Bad status - a protocol
 * stack unwinding through C is undefined behaviour, and several of the stacks
 * in the inventory do throw.
 */
typedef struct otgate_driver_vtable {
    /*
     * Size of this struct as the DRIVER compiled it. The host checks it before
     * calling any optional (later-added) entry, which is what lets the table
     * grow without bumping OTGATE_DRIVER_ABI_VERSION.
     */
    size_t vtable_size;

    otgate_driver_handle (*create)(void);
    void (*destroy)(otgate_driver_handle);

    otgate_status (*connect)(otgate_driver_handle, const otgate_connection_config*);
    otgate_status (*disconnect)(otgate_driver_handle);
    otgate_connection_state (*state)(otgate_driver_handle);

    /* Required when OTGATE_CAP_BROWSE is declared, else may be NULL. */
    otgate_status (*browse)(otgate_driver_handle, const otgate_node_ref* parent,
                            otgate_str cursor, otgate_browse_page* out);

    /*
     * Required when OTGATE_CAP_POLL is declared. `out` is an array of `count`
     * entries supplied by the host; the driver fills every one, using a Bad
     * quality for nodes it could not read rather than leaving them untouched.
     */
    otgate_status (*read)(otgate_driver_handle, const otgate_node_ref* nodes,
                          size_t count, otgate_vqt* out);

    /*
     * Required when OTGATE_CAP_WRITE is declared. `out` receives one status per
     * request: a partial failure is normal and must be reported per node, not
     * collapsed into one overall error, or the caller cannot tell which
     * setpoint landed.
     */
    otgate_status (*write)(otgate_driver_handle, const otgate_write_request* requests,
                           size_t count, otgate_status* out);

    /* Required when OTGATE_CAP_SUBSCRIBE is declared. */
    otgate_status (*subscribe)(otgate_driver_handle, const otgate_node_ref* nodes,
                               size_t count, const otgate_subscribe_options*,
                               otgate_data_callback, void* user_data);
    otgate_status (*unsubscribe_all)(otgate_driver_handle);

    /* Optional: the host tolerates NULL and simply does not learn about state
     * changes until it next calls state(). */
    otgate_status (*set_state_callback)(otgate_driver_handle, otgate_state_callback,
                                        void* user_data);

    /*
     * Releases whatever the previous browse() returned on this instance. A
     * driver that returns borrowed views into its own storage uses this to know
     * when the host is done; one that owns nothing may leave it NULL.
     */
    void (*release_browse_page)(otgate_driver_handle);

    /*
     * Optional: give the driver the datasource thread for up to budget_ms.
     *
     * WHY THIS EXISTS. The threading contract says a driver whose library
     * brings its own threads marshals onto the datasource thread - but without
     * this entry there is nowhere to marshal TO. open62541's client has to be
     * driven by UA_Client_run_iterate, paho delivers on its own thread, and a
     * Modbus RTU driver may want to walk a scan list in slices. All of them
     * need the host to hand them the thread, periodically, so they can pump
     * their stack and deliver their DataCallback from it.
     *
     * The host calls this once per worker iteration, on the datasource thread,
     * between connect and disconnect. A driver may invoke its data callback
     * from inside it. budget_ms is how long the host is willing to wait; a
     * driver that blocks longer delays that datasource's writes and its own
     * reconnect, and nothing else.
     *
     * NULL means the driver has nothing to pump, which is the normal case for
     * a purely synchronous protocol.
     */
    otgate_status (*service)(otgate_driver_handle, uint32_t budget_ms);
} otgate_driver_vtable;

/* ------------------------------------------------------------------------
 * The entry point
 * ------------------------------------------------------------------------ */

typedef struct otgate_driver_descriptor {
    /* Must equal OTGATE_DRIVER_ABI_VERSION or the host refuses the module. */
    uint32_t abi_version;

    /* Bitwise OR of otgate_capability_bits. */
    uint32_t capabilities;

    /* Stable machine id, e.g. "modbus", "opcua-client". Null-terminated. */
    const char* id;
    /* Human name for the UI, null-terminated. */
    const char* name;
    /* The driver's own version, null-terminated. */
    const char* version;

    const otgate_driver_vtable* vtable;
} otgate_driver_descriptor;

/*
 * THE symbol a driver module exports. Must be callable before any instance
 * exists and must not allocate or connect to anything - the host calls it
 * purely to decide whether the module is loadable.
 *
 * The returned pointer must stay valid for the lifetime of the loaded module,
 * so in practice it points at a static.
 */
#define OTGATE_DRIVER_ENTRY_SYMBOL "otgate_driver_entry"

typedef const otgate_driver_descriptor* (*otgate_driver_entry_fn)(void);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* OTGATE_DRIVER_ABI_H */
