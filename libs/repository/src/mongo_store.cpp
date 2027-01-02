#include "otgate/repository/mongo_store.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <bsoncxx/builder/basic/array.hpp>
#include <bsoncxx/builder/basic/document.hpp>
#include <bsoncxx/builder/basic/kvp.hpp>
#include <bsoncxx/types.hpp>
#include <mongocxx/bulk_write.hpp>
#include <mongocxx/client.hpp>
#include <mongocxx/collection.hpp>
#include <mongocxx/exception/bulk_write_exception.hpp>
#include <mongocxx/exception/exception.hpp>
#include <mongocxx/exception/operation_exception.hpp>
#include <mongocxx/instance.hpp>
#include <mongocxx/model/replace_one.hpp>
#include <mongocxx/model/update_one.hpp>
#include <mongocxx/options/change_stream.hpp>
#include <mongocxx/options/find.hpp>
#include <mongocxx/options/find_one_and_update.hpp>
#include <mongocxx/options/index.hpp>
#include <mongocxx/options/insert.hpp>
#include <mongocxx/pool.hpp>
#include <mongocxx/uri.hpp>

#include "otgate/common/log.hpp"
#include "bson_codec.hpp"

namespace otgate::repository {
namespace {

using namespace std::string_view_literals;

using bsoncxx::builder::basic::kvp;
using bsoncxx::builder::basic::make_document;
using bsoncxx::builder::basic::sub_array;
namespace field = codec::field;

constexpr std::string_view kModelCollection = "model.objects";
constexpr std::string_view kCounterCollection = "model.counters";
constexpr std::string_view kHistoryCollection = "history.samples";
constexpr std::string_view kCounterId = "model";

/// Duplicate key. The one write error that is not a failure here: an archived
/// sample replayed by store-and-forward is already present, which is exactly
/// what idempotence is supposed to mean.
constexpr int kDuplicateKey = 11000;

/// Quality codes at or above this are Bad (top two bits 0b10 or 0b11). Used as
/// a numeric predicate so the database, not the client, drops bad samples from
/// a trend query.
constexpr std::int64_t kFirstBadQuality = 0x8000'0000;

spdlog::logger& logger() {
    static const std::string kName{"repo.mongo"};
    return *log::get(kName);
}

/// mongocxx reports everything by exception; the rest of the gateway reports by
/// Status. This is the single boundary between the two, so no call site has to
/// remember to catch.
template<typename Fn>
[[nodiscard]] auto guarded(std::string_view what,
                           Fn&& fn) -> decltype(std::forward<Fn>(fn)()) {
    using Ret = decltype(std::forward<Fn>(fn)());
    try {
        return std::forward<Fn>(fn)();
    } catch (const mongocxx::operation_exception& e) {
        return Ret{Status{StatusCode::BadCommunicationError,
                          std::string{what} + ": " + e.what()}};
    } catch (const mongocxx::exception& e) {
        return Ret{Status{StatusCode::BadCommunicationError,
                          std::string{what} + ": " + e.what()}};
    } catch (const std::exception& e) {
        return Ret{
            Status{StatusCode::BadInternalError, std::string{what} + ": " + e.what()}};
    }
}

/// The one mongocxx::instance a process may have. A static local gives it
/// thread-safe, lazy, once-only construction without an explicit init call in
/// every main(), which a plugin loaded by dlopen could not make anyway.
void ensureInstance() {
    static const mongocxx::instance kInstance{};
    (void)kInstance;
}

/// Escape regex metacharacters so a path can be used in an anchored pattern.
///
/// Subtree queries are anchored regexes on the indexed `path` field, which
/// MongoDB can serve from the index. The segment-array alternative would need a
/// separate index per depth, and a plain string-prefix range would match a
/// sibling: "/Plant" would capture "/PlantB".
[[nodiscard]] std::string escapeRegex(std::string_view text) {
    static constexpr std::string_view kSpecial{R"(\^$.|?*+()[]{})"};
    std::string escaped;
    escaped.reserve(text.size() + 8);
    for (const char c : text) {
        if (kSpecial.find(c) != std::string_view::npos) {
            escaped.push_back('\\');
        }
        escaped.push_back(c);
    }
    return escaped;
}

/// Matches @p path and everything beneath it, and nothing else.
[[nodiscard]] bsoncxx::document::value subtreeFilter(const ObjectPath& path) {
    if (path.isRoot()) {
        return make_document();
    }
    const std::string pattern = "^" + escapeRegex(path.toString()) + "(/|$)";
    return make_document(kvp(field::kPath, make_document(kvp("$regex"sv, pattern))));
}

[[nodiscard]] bsoncxx::types::b_date toDate(Timestamp stamp) {
    return bsoncxx::types::b_date{std::chrono::milliseconds{stamp.toBsonMillis()}};
}

// ---------------------------------------------------------------------------
// Model store
// ---------------------------------------------------------------------------

class MongoModelStore final : public ModelStore {
public:
    MongoModelStore(mongocxx::pool& pool, std::string database, bool changeStreams)
        : pool_(pool), database_(std::move(database)), changeStreams_(changeStreams) {}

    ~MongoModelStore() override {
        const auto status = unwatch();
        if (!status.isGood()) {
            logger().warn("model store: stopping the change stream failed ({})",
                          status.toString());
        }
    }

    MongoModelStore(const MongoModelStore&) = delete;
    MongoModelStore& operator=(const MongoModelStore&) = delete;
    MongoModelStore(MongoModelStore&&) = delete;
    MongoModelStore& operator=(MongoModelStore&&) = delete;

    [[nodiscard]] Result<ObjectId> create(const Object& object) override;
    [[nodiscard]] Status update(const Object& object) override;
    [[nodiscard]] Status remove(ObjectId objectId, bool recursive) override;
    [[nodiscard]] Status move(ObjectId objectId, const ObjectPath& newPath) override;
    [[nodiscard]] Status setState(ObjectId objectId, ObjectState state,
                                  std::string_view detail) override;

    [[nodiscard]] Result<Object> get(ObjectId objectId) override;
    [[nodiscard]] Result<Object> getByPath(const ObjectPath& path) override;
    [[nodiscard]] Result<std::vector<Object>> children(ObjectId parent) override;
    [[nodiscard]] Result<std::vector<Object>> subtree(const ObjectPath& path) override;
    [[nodiscard]] Result<std::vector<Object>> query(const ModelQuery& query) override;
    [[nodiscard]] Result<bool> exists(const ObjectPath& path) override;
    [[nodiscard]] Result<std::uint64_t> currentConfigVersion() override;

    [[nodiscard]] Status watch(ChangeCallback callback) override;
    [[nodiscard]] Status unwatch() override;

    [[nodiscard]] Status ensureSchema();

private:
    [[nodiscard]] mongocxx::collection objects(mongocxx::pool::entry& client) {
        return (*client)[database_][kModelCollection];
    }

    /// Allocate the next ObjectId and configVersion in one atomic step.
    ///
    /// Both come from one counters document so a create is a single round trip
    /// and the two can never drift apart under concurrent writers.
    [[nodiscard]] Result<std::pair<ObjectId, std::uint64_t>> allocate(
        mongocxx::pool::entry& client, bool withId);

    /// Load an object plus its derived child list.
    [[nodiscard]] Result<Object> loadWithChildren(mongocxx::pool::entry& client,
                                                  const bsoncxx::document::view& filter);

    [[nodiscard]] Result<std::vector<Object>> loadMany(
        mongocxx::pool::entry& client, const bsoncxx::document::view& filter,
        std::size_t limit);

    void watchLoop();
    void deliver(const ModelChange& change);

    mongocxx::pool& pool_;
    std::string database_;
    bool changeStreams_;

    std::mutex callbackMutex_;
    ChangeCallback callback_;
    std::atomic<bool> watching_{false};
    std::thread watcher_;
};

Result<std::pair<ObjectId, std::uint64_t>> MongoModelStore::allocate(
    mongocxx::pool::entry& client, bool withId) {
    using Ret = Result<std::pair<ObjectId, std::uint64_t>>;
    return guarded("allocating an object id", [&]() -> Ret {
        mongocxx::options::find_one_and_update options;
        options.upsert(true);
        options.return_document(mongocxx::options::return_document::k_after);

        bsoncxx::builder::basic::document increment;
        increment.append(kvp("configVersion"sv, std::int64_t{1}));
        if (withId) {
            increment.append(kvp("nextId"sv, std::int64_t{1}));
        }

        auto result = (*client)[database_][kCounterCollection].find_one_and_update(
            make_document(kvp(field::kId, kCounterId)),
            make_document(kvp("$inc"sv, increment.extract())), options);
        if (!result) {
            return Status{StatusCode::BadInternalError,
                          "the counters document did not come back"};
        }
        const auto view = result->view();
        const auto version = view["configVersion"];
        if (!version || version.type() != bsoncxx::type::k_int64) {
            return Status{StatusCode::BadDecodingError,
                          "the counters document has no configVersion"};
        }
        ObjectId id;
        if (withId) {
            const auto next = view["nextId"];
            if (!next || next.type() != bsoncxx::type::k_int64) {
                return Status{StatusCode::BadDecodingError,
                              "the counters document has no nextId"};
            }
            id = ObjectId{static_cast<ObjectId::value_type>(next.get_int64().value)};
        }
        return std::pair{id, static_cast<std::uint64_t>(version.get_int64().value)};
    });
}

Result<Object> MongoModelStore::loadWithChildren(mongocxx::pool::entry& client,
                                                 const bsoncxx::document::view& filter) {
    return guarded("reading an object", [&]() -> Result<Object> {
        auto document = objects(client).find_one(filter);
        if (!document) {
            return Status{StatusCode::BadNodeIdUnknown, "no such object"};
        }
        auto object = codec::decodeObject(document->view());
        if (!object) {
            return object.status();
        }
        // children is derived rather than stored: persisting it would give the
        // tree two representations that can disagree after a crash mid-write.
        auto cursor = objects(client).find(
            make_document(
                kvp(field::kParent, static_cast<std::int64_t>(object->id.value()))),
            [] {
                mongocxx::options::find options;
                options.projection(make_document(kvp(field::kId, 1)));
                return options;
            }());
        for (const auto& child : cursor) {
            if (const auto id = child[field::kId];
                id && id.type() == bsoncxx::type::k_int64) {
                object->children.emplace_back(
                    static_cast<ObjectId::value_type>(id.get_int64().value));
            }
        }
        std::ranges::sort(object->children);
        return object;
    });
}

Result<std::vector<Object>> MongoModelStore::loadMany(
    mongocxx::pool::entry& client, const bsoncxx::document::view& filter,
    std::size_t limit) {
    return guarded("querying the model", [&]() -> Result<std::vector<Object>> {
        mongocxx::options::find options;
        // Path order is hierarchy order - ObjectPath sorts a parent immediately
        // before its children - so one index gives both.
        options.sort(make_document(kvp(field::kPath, 1)));
        if (limit > 0) {
            options.limit(static_cast<std::int64_t>(limit));
        }

        std::vector<Object> result;
        auto cursor = objects(client).find(filter, options);
        for (const auto& document : cursor) {
            auto object = codec::decodeObject(document);
            if (!object) {
                return object.status();
            }
            result.push_back(*std::move(object));
        }
        return result;
    });
}

Result<ObjectId> MongoModelStore::create(const Object& object) {
    auto client = pool_.acquire();

    // Resolve the parent first: containment and the path relationship are both
    // checked against it, and a child whose path does not sit under its parent's
    // would make the tree and the path index disagree about where it lives.
    std::optional<ObjectKind> parentKind;
    if (object.parent.isValid()) {
        auto parent = get(object.parent);
        if (!parent) {
            return Status{StatusCode::BadNodeIdUnknown,
                          "parent " + object.parent.toString() + " does not exist"};
        }
        parentKind = parent->kind;
        if (!(object.path.parent() == parent->path)) {
            return Status{StatusCode::BadInvalidArgument,
                          "path " + object.path.toString() + " is not under parent " +
                              parent->path.toString()};
        }
    } else if (object.path.depth() != 1) {
        return Status{StatusCode::BadInvalidArgument,
                      "object without a parent must be at the top level, got " +
                          object.path.toString()};
    }

    if (const auto valid = object.validate(parentKind); !valid) {
        return valid;
    }

    auto allocated = allocate(client, true);
    if (!allocated) {
        return allocated.status();
    }

    Object stored = object;
    stored.id = allocated->first;
    stored.configVersion = allocated->second;
    stored.children.clear();

    const auto insert = guarded("creating an object", [&]() -> Status {
        try {
            objects(client).insert_one(codec::encodeObject(stored).view());
        } catch (const mongocxx::bulk_write_exception& e) {
            if (e.code().value() == kDuplicateKey) {
                // The unique index on `path` is the authority, not the lookup
                // above: two Cores creating the same path concurrently both pass
                // that check and only one insert can win.
                return Status{StatusCode::BadAlreadyExists,
                              "an object already exists at " + stored.path.toString()};
            }
            throw;
        }
        return Status::ok();
    });
    if (!insert) {
        return insert;
    }
    return stored.id;
}

Status MongoModelStore::update(const Object& object) {
    auto client = pool_.acquire();

    auto current = get(object.id);
    if (!current) {
        return current.status();
    }
    if (object.kind != current->kind) {
        return Status{StatusCode::BadInvalidArgument,
                      "an object's kind cannot be changed after creation"};
    }
    if (!(object.path == current->path) || object.parent != current->parent) {
        return Status{StatusCode::BadInvalidArgument,
                      "use move() to change an object's path or parent"};
    }

    std::optional<ObjectKind> parentKind;
    if (current->parent.isValid()) {
        auto parent = get(current->parent);
        if (!parent) {
            return parent.status();
        }
        parentKind = parent->kind;
    }
    if (const auto valid = object.validate(parentKind); !valid) {
        return valid;
    }

    auto allocated = allocate(client, false);
    if (!allocated) {
        return allocated.status();
    }

    return guarded("updating an object", [&]() -> Status {
        bsoncxx::builder::basic::document properties;
        for (const auto& [key, value] : object.properties) {
            properties.append(kvp(key, codec::encodeVariant(value)));
        }
        const auto result = objects(client).update_one(
            make_document(kvp(field::kId, static_cast<std::int64_t>(object.id.value()))),
            make_document(
                kvp("$set",
                    make_document(kvp(field::kDescription, object.description),
                                  kvp(field::kProperties, properties.extract()),
                                  kvp(field::kConfigVersion,
                                      static_cast<std::int64_t>(allocated->second))))));
        if (!result || result->matched_count() == 0) {
            return Status{StatusCode::BadNodeIdUnknown,
                          "no object with id " + object.id.toString()};
        }
        return Status::ok();
    });
}

Status MongoModelStore::remove(ObjectId objectId, bool recursive) {
    auto client = pool_.acquire();

    auto object = get(objectId);
    if (!object) {
        return object.status();
    }
    if (!object->children.empty() && !recursive) {
        // Orphaning a subtree would leave objects the namespace can no longer
        // reach while the historian keeps writing to them.
        return Status{StatusCode::BadInvalidState,
                      object->path.toString() + " has " +
                          std::to_string(object->children.size()) +
                          " children; pass recursive to delete them"};
    }

    auto allocated = allocate(client, false);
    if (!allocated) {
        return allocated.status();
    }

    const ObjectPath path = object->path;
    return guarded("deleting an object", [&]() -> Status {
        objects(client).delete_many(subtreeFilter(path).view());
        return Status::ok();
    });
}

Status MongoModelStore::move(ObjectId objectId, const ObjectPath& newPath) {
    auto client = pool_.acquire();

    auto object = get(objectId);
    if (!object) {
        return object.status();
    }
    const ObjectPath oldPath = object->path;
    if (oldPath == newPath) {
        return Status::ok();
    }
    if (oldPath.contains(newPath)) {
        return Status{StatusCode::BadInvalidArgument,
                      "cannot move " + oldPath.toString() + " beneath itself"};
    }
    if (const auto taken = exists(newPath); taken && *taken) {
        return Status{StatusCode::BadAlreadyExists,
                      "an object already exists at " + newPath.toString()};
    }

    ObjectId newParentId;
    if (newPath.depth() > 1) {
        auto parent = getByPath(newPath.parent());
        if (!parent) {
            return Status{StatusCode::BadNodeIdUnknown,
                          "no object at " + newPath.parent().toString()};
        }
        newParentId = parent->id;
        if (!canContain(parent->kind, object->kind)) {
            return Status{StatusCode::BadInvalidArgument,
                          std::string{objectKindName(object->kind)} +
                              " may not live under " +
                              std::string{objectKindName(parent->kind)}};
        }
    }

    // Rebuild every descendant path before writing any of them: a move can push
    // a deep descendant past the depth or length limit, and a half-applied move
    // leaves the tree and the path index disagreeing.
    auto affected = subtree(oldPath);
    if (!affected) {
        return affected.status();
    }
    const auto oldSegments = oldPath.segments().size();
    std::vector<std::pair<ObjectId, ObjectPath>> rebuilt;
    rebuilt.reserve(affected->size());
    for (const auto& node : *affected) {
        std::vector<std::string> segments = newPath.segments();
        const auto& current = node.path.segments();
        segments.insert(segments.end(),
                        current.begin() + static_cast<std::ptrdiff_t>(oldSegments),
                        current.end());
        auto path = ObjectPath::fromSegments(segments);
        if (!path) {
            return path.status();
        }
        rebuilt.emplace_back(node.id, *std::move(path));
    }

    auto allocated = allocate(client, false);
    if (!allocated) {
        return allocated.status();
    }
    const auto version = static_cast<std::int64_t>(allocated->second);

    return guarded("moving a subtree", [&]() -> Status {
        // Built up front and kept alive: a bulk model holds views, so documents
        // created inline in the append loop would be freed before execute().
        std::vector<std::pair<bsoncxx::document::value, bsoncxx::document::value>> ops;
        ops.reserve(rebuilt.size());
        for (const auto& [id, rebuiltPath] : rebuilt) {
            bsoncxx::builder::basic::document set;
            set.append(kvp(field::kPath, rebuiltPath.toString()));
            set.append(kvp(field::kSegments, [&rebuiltPath](sub_array array) {
                for (const auto& segment : rebuiltPath.segments()) {
                    array.append(segment);
                }
            }));
            set.append(
                kvp(field::kDepth, static_cast<std::int32_t>(rebuiltPath.depth())));
            set.append(kvp(field::kConfigVersion, version));
            if (id == objectId) {
                set.append(
                    kvp(field::kParent, static_cast<std::int64_t>(newParentId.value())));
            }
            ops.emplace_back(
                make_document(kvp(field::kId, static_cast<std::int64_t>(id.value()))),
                make_document(kvp("$set"sv, set.extract())));
        }

        auto bulk = objects(client).create_bulk_write();
        for (const auto& [filter, update] : ops) {
            bulk.append(mongocxx::model::update_one{filter.view(), update.view()});
        }
        if (!bulk.execute()) {
            return Status{StatusCode::BadInternalError, "the move reported no result"};
        }
        return Status::ok();
    });
}

Status MongoModelStore::setState(ObjectId objectId, ObjectState state,
                                 std::string_view detail) {
    auto client = pool_.acquire();
    // configVersion is deliberately not touched: a device flapping between
    // Operational and Faulted must not trigger a configuration push to every
    // Connector on each transition.
    return guarded("recording object state", [&]() -> Status {
        const auto result = objects(client).update_one(
            make_document(kvp(field::kId, static_cast<std::int64_t>(objectId.value()))),
            make_document(
                kvp("$set"sv,
                    make_document(kvp(field::kState, objectStateName(state)),
                                  kvp(field::kStatusDetail, std::string{detail})))));
        if (!result || result->matched_count() == 0) {
            return Status{StatusCode::BadNodeIdUnknown,
                          "no object with id " + objectId.toString()};
        }
        return Status::ok();
    });
}

Result<Object> MongoModelStore::get(ObjectId objectId) {
    auto client = pool_.acquire();
    auto object = loadWithChildren(
        client,
        make_document(kvp(field::kId, static_cast<std::int64_t>(objectId.value())))
            .view());
    if (!object && object.code() == StatusCode::BadNodeIdUnknown) {
        return Status{StatusCode::BadNodeIdUnknown,
                      "no object with id " + objectId.toString()};
    }
    return object;
}

Result<Object> MongoModelStore::getByPath(const ObjectPath& path) {
    auto client = pool_.acquire();
    auto object = loadWithChildren(
        client, make_document(kvp(field::kPath, path.toString())).view());
    if (!object && object.code() == StatusCode::BadNodeIdUnknown) {
        return Status{StatusCode::BadNodeIdUnknown, "no object at " + path.toString()};
    }
    return object;
}

Result<std::vector<Object>> MongoModelStore::children(ObjectId parent) {
    if (const auto exists = get(parent); !exists) {
        return exists.status();
    }
    auto client = pool_.acquire();
    return loadMany(
        client,
        make_document(kvp(field::kParent, static_cast<std::int64_t>(parent.value())))
            .view(),
        0);
}

Result<std::vector<Object>> MongoModelStore::subtree(const ObjectPath& path) {
    if (const auto root = getByPath(path); !root) {
        return root.status();
    }
    auto client = pool_.acquire();
    return loadMany(client, subtreeFilter(path).view(), 0);
}

Result<std::vector<Object>> MongoModelStore::query(const ModelQuery& query) {
    auto client = pool_.acquire();

    bsoncxx::builder::basic::document filter;
    if (query.kind) {
        filter.append(kvp(field::kKind, objectKindName(*query.kind)));
    }
    if (query.archivable) {
        filter.append(kvp(field::kArchivable, *query.archivable));
    }

    // Both `under` and `connector` are subtree predicates; when both are given
    // they are ANDed with $and rather than overwriting each other's regex.
    std::vector<bsoncxx::document::value> subtrees;
    if (query.under) {
        subtrees.push_back(subtreeFilter(*query.under));
    }
    if (query.connector) {
        auto connector = get(*query.connector);
        if (!connector) {
            return connector.status();
        }
        subtrees.push_back(subtreeFilter(connector->path));
    }
    if (subtrees.size() == 1) {
        for (const auto& element : subtrees.front().view()) {
            filter.append(kvp(element.key(), element.get_value()));
        }
    } else if (subtrees.size() > 1) {
        filter.append(kvp("$and"sv, [&subtrees](sub_array array) {
            for (const auto& clause : subtrees) {
                array.append(clause.view());
            }
        }));
    }

    return loadMany(client, filter.extract().view(), query.limit);
}

Result<bool> MongoModelStore::exists(const ObjectPath& path) {
    auto client = pool_.acquire();
    return guarded("checking for a path", [&]() -> Result<bool> {
        return objects(client).count_documents(
                   make_document(kvp(field::kPath, path.toString()))) > 0;
    });
}

Result<std::uint64_t> MongoModelStore::currentConfigVersion() {
    auto client = pool_.acquire();
    return guarded("reading the config version", [&]() -> Result<std::uint64_t> {
        auto document = (*client)[database_][kCounterCollection].find_one(
            make_document(kvp(field::kId, kCounterId)));
        if (!document) {
            return std::uint64_t{0};  // nothing has been written yet
        }
        const auto version = document->view()["configVersion"];
        if (!version || version.type() != bsoncxx::type::k_int64) {
            return std::uint64_t{0};
        }
        return static_cast<std::uint64_t>(version.get_int64().value);
    });
}

Status MongoModelStore::ensureSchema() {
    auto client = pool_.acquire();
    return guarded("creating model indexes", [&]() -> Status {
        auto collection = objects(client);
        // Unique on path: two objects at one path would make every lookup by
        // path a coin flip, and the UI addresses by path.
        collection.create_index(make_document(kvp(field::kPath, 1)), [] {
            mongocxx::options::index options;
            options.unique(true);
            return options;
        }());
        collection.create_index(make_document(kvp(field::kParent, 1)));
        collection.create_index(make_document(kvp(field::kKind, 1)));
        collection.create_index(make_document(kvp(field::kConfigVersion, 1)));
        collection.create_index(
            make_document(kvp(field::kArchivable, 1), kvp(field::kPath, 1)));
        return Status::ok();
    });
}

void MongoModelStore::deliver(const ModelChange& change) {
    ChangeCallback callback;
    {
        const std::lock_guard lock{callbackMutex_};
        callback = callback_;
    }
    if (callback) {
        callback(change);
    }
}

void MongoModelStore::watchLoop() {
    while (watching_.load()) {
        try {
            auto client = pool_.acquire();
            mongocxx::options::change_stream options;
            // Without updateLookup an `update` event carries only the changed
            // fields, which is not enough for a Connector to re-apply an
            // object's configuration.
            options.full_document("updateLookup");
            auto stream = objects(client).watch(options);
            for (const auto& event : stream) {
                if (!watching_.load()) {
                    return;
                }
                const auto operation = event["operationType"];
                if (!operation || operation.type() != bsoncxx::type::k_string) {
                    continue;
                }
                const std::string_view type = operation.get_string().value;

                ModelChange change;
                if (type == "insert") {
                    change.type = ChangeType::Created;
                } else if (type == "update" || type == "replace") {
                    change.type = ChangeType::Updated;
                } else if (type == "delete") {
                    change.type = ChangeType::Deleted;
                } else {
                    // invalidate, drop, rename: nothing a Connector can act on.
                    continue;
                }

                if (const auto full = event["fullDocument"];
                    full && full.type() == bsoncxx::type::k_document) {
                    auto object = codec::decodeObject(full.get_document().value);
                    if (!object) {
                        logger().warn("model watch: undecodable document ({})",
                                      object.status().toString());
                        continue;
                    }
                    change.objectId = object->id;
                    change.path = object->path;
                    change.configVersion = object->configVersion;
                    if (change.type != ChangeType::Deleted) {
                        change.object = *std::move(object);
                    }
                } else if (const auto key = event["documentKey"];
                           key && key.type() == bsoncxx::type::k_document) {
                    // A delete carries only the key. The id is enough for a
                    // Connector to drop the object; the path is not recoverable
                    // from the oplog without pre-images enabled, so it is left
                    // empty rather than guessed.
                    if (const auto id = key.get_document().value[field::kId];
                        id && id.type() == bsoncxx::type::k_int64) {
                        change.objectId = ObjectId{
                            static_cast<ObjectId::value_type>(id.get_int64().value)};
                    }
                }

                deliver(change);
            }
        } catch (const mongocxx::exception& e) {
            if (!watching_.load()) {
                return;
            }
            // A change stream dies on a primary election or a network blip.
            // Resuming is the whole point of watching, so log and reopen rather
            // than leaving Connectors silently unconfigured.
            logger().warn("model watch: stream ended ({}), reopening", e.what());
            std::this_thread::sleep_for(std::chrono::seconds{1});
        }
    }
}

Status MongoModelStore::watch(ChangeCallback callback) {
    if (!callback) {
        return Status{StatusCode::BadInvalidArgument, "callback is empty"};
    }
    if (!changeStreams_) {
        return Status{StatusCode::BadNotSupported,
                      "change streams need a replica set; this deployment is a "
                      "standalone mongod, so Connectors must poll configVersion"};
    }
    {
        const std::lock_guard lock{callbackMutex_};
        if (callback_) {
            return Status{StatusCode::BadInvalidState, "a watcher is already registered"};
        }
        callback_ = std::move(callback);
    }
    watching_.store(true);
    watcher_ = std::thread{[this] { watchLoop(); }};
    return Status::ok();
}

Status MongoModelStore::unwatch() {
    watching_.store(false);
    if (watcher_.joinable()) {
        // The stream blocks in its own cursor; it notices the flag on the next
        // event or on its own timeout. Detaching would leave it using the pool
        // after this object is gone.
        watcher_.join();
    }
    const std::lock_guard lock{callbackMutex_};
    callback_ = nullptr;
    return Status::ok();
}

// ---------------------------------------------------------------------------
// History store
// ---------------------------------------------------------------------------

class MongoHistoryStore final : public HistoryStore {
public:
    MongoHistoryStore(mongocxx::pool& pool, std::string database,
                      std::chrono::seconds retention)
        : pool_(pool), database_(std::move(database)), retention_(retention) {}

    [[nodiscard]] Status write(std::span<const HistorySample> samples) override;
    [[nodiscard]] Result<HistoryPage> readRaw(const RawQuery& query) override;
    [[nodiscard]] Result<std::vector<AggregateBin>> readAggregate(
        const AggregateQuery& query) override;
    [[nodiscard]] Result<std::optional<HistorySample>> readValueAt(ObjectId objectId,
                                                                   Timestamp at) override;
    [[nodiscard]] Result<SeriesInfo> seriesInfo(ObjectId objectId) override;
    [[nodiscard]] Status erase(ObjectId objectId, TimeRange range) override;
    [[nodiscard]] Status flush() override;

    [[nodiscard]] Status ensureSchema();

private:
    [[nodiscard]] mongocxx::collection archive(mongocxx::pool::entry& client) {
        return (*client)[database_][kHistoryCollection];
    }

    /// Fetch raw samples in a range, exact to the nanosecond.
    [[nodiscard]] Result<std::vector<HistorySample>> fetchRange(
        mongocxx::pool::entry& client, ObjectId objectId, TimeRange range);

    mongocxx::pool& pool_;
    std::string database_;
    std::chrono::seconds retention_;
};

Status MongoHistoryStore::write(std::span<const HistorySample> samples) {
    if (samples.empty()) {
        return Status::ok();
    }
    for (const auto& sample : samples) {
        if (!sample.objectId.isValid()) {
            return Status{StatusCode::BadInvalidArgument,
                          "history sample has no object id"};
        }
        if (sample.vqt.sourceTime.isNone()) {
            return Status{StatusCode::BadInvalidTimestamp,
                          "history sample has no source timestamp"};
        }
    }

    auto client = pool_.acquire();
    return guarded("writing history", [&]() -> Status {
        std::vector<bsoncxx::document::value> documents;
        documents.reserve(samples.size());
        for (const auto& sample : samples) {
            documents.push_back(codec::encodeSample(sample));
        }

        // Fast path: one unordered bulk insert. Unordered so a duplicate in the
        // middle of a replayed batch does not stop the samples behind it.
        std::vector<std::size_t> duplicates;
        try {
            mongocxx::options::insert options;
            options.ordered(false);
            archive(client).insert_many(documents, options);
        } catch (const mongocxx::bulk_write_exception& e) {
            // Duplicates are the expected outcome of a store-and-forward replay,
            // not a failure. Anything else is.
            if (!e.raw_server_error()) {
                throw;
            }
            const auto errors = e.raw_server_error()->view()["writeErrors"];
            if (!errors || errors.type() != bsoncxx::type::k_array) {
                throw;
            }
            for (const auto& error : errors.get_array().value) {
                const auto code = error["code"];
                const auto index = error["index"];
                if (!code || code.get_int32().value != kDuplicateKey) {
                    throw;
                }
                if (index) {
                    duplicates.push_back(
                        static_cast<std::size_t>(index.get_int32().value));
                }
            }
        }

        if (duplicates.empty()) {
            return Status::ok();
        }

        // A replayed sample should carry the same value as the one already
        // stored, but if a driver has since corrected it, last write wins -
        // which is what the in-memory reference store does, so both backends
        // answer the same way.
        // The id documents are kept alive in their own vector: a bulk model
        // holds a view, so building one from a temporary would leave it
        // pointing at freed memory by the time execute() reads it.
        std::vector<bsoncxx::document::value> ids;
        ids.reserve(duplicates.size());
        for (const std::size_t index : duplicates) {
            ids.push_back(codec::encodeSampleId(samples[index]));
        }

        auto bulk = archive(client).create_bulk_write();
        for (std::size_t i = 0; i < duplicates.size(); ++i) {
            bulk.append(mongocxx::model::replace_one{ids[i].view(),
                                                     documents[duplicates[i]].view()});
        }
        bulk.execute();
        return Status::ok();
    });
}

Result<std::vector<HistorySample>> MongoHistoryStore::fetchRange(
    mongocxx::pool::entry& client, ObjectId objectId, TimeRange range) {
    return guarded("reading history", [&]() -> Result<std::vector<HistorySample>> {
        mongocxx::options::find options;
        options.sort(make_document(kvp("_id.t"sv, 1), kvp("_id.ns"sv, 1)));

        // The stored date is millisecond-resolution, so the range is widened to
        // whole milliseconds here and narrowed exactly below. Querying only the
        // millisecond would include a sample that falls inside the boundary
        // millisecond but outside the requested nanosecond range.
        auto cursor = archive(client).find(
            make_document(
                kvp("_id.o"sv, static_cast<std::int64_t>(objectId.value())),
                kvp("_id.t"sv, make_document(kvp("$gte"sv, toDate(range.start)),
                                             kvp("$lte"sv, toDate(range.end))))),
            options);

        std::vector<HistorySample> result;
        for (const auto& document : cursor) {
            auto sample = codec::decodeSample(document);
            if (!sample) {
                return sample.status();
            }
            if (!range.contains(sample->vqt.sourceTime)) {
                continue;
            }
            result.push_back(*std::move(sample));
        }
        return result;
    });
}

Result<HistoryPage> MongoHistoryStore::readRaw(const RawQuery& query) {
    auto client = pool_.acquire();
    return guarded("paging history", [&]() -> Result<HistoryPage> {
        bsoncxx::builder::basic::document timeFilter;
        Timestamp lowerBound = query.range.start;
        Timestamp upperBound = query.range.end;
        if (query.after) {
            if (query.descending) {
                upperBound = std::min(upperBound, *query.after);
            } else {
                lowerBound = std::max(lowerBound, *query.after);
            }
        }
        timeFilter.append(kvp("$gte"sv, toDate(lowerBound)));
        timeFilter.append(kvp("$lte"sv, toDate(upperBound)));

        bsoncxx::builder::basic::document filter;
        filter.append(kvp("_id.o"sv, static_cast<std::int64_t>(query.objectId.value())));
        filter.append(kvp("_id.t"sv, timeFilter.extract()));
        if (!query.includeBad) {
            // The database drops bad samples, not the client: a trend should
            // not pay to transfer readings the device disowned.
            filter.append(
                kvp(field::kQuality, make_document(kvp("$lt"sv, kFirstBadQuality))));
        }

        const std::size_t limit = query.limit > 0 ? query.limit : 0;
        mongocxx::options::find options;
        const std::int32_t direction = query.descending ? -1 : 1;
        options.sort(
            make_document(kvp("_id.t"sv, direction), kvp("_id.ns"sv, direction)));
        if (limit > 0) {
            // One extra document tells us whether a further page exists without
            // a second round trip.
            options.limit(static_cast<std::int64_t>(limit) + 1);
        }

        HistoryPage page;
        std::optional<Timestamp> lastSeen;
        std::size_t seen = 0;
        auto cursor = archive(client).find(filter.extract().view(), options);
        for (const auto& document : cursor) {
            auto sample = codec::decodeSample(document);
            if (!sample) {
                return sample.status();
            }
            ++seen;
            lastSeen = sample->vqt.sourceTime;

            // Exact bounds, now that the millisecond-granular filter has done
            // the index work.
            const bool afterCursor =
                !query.after ||
                (query.descending ? sample->vqt.sourceTime < *query.after
                                  : sample->vqt.sourceTime > *query.after);
            if (!query.range.contains(sample->vqt.sourceTime) || !afterCursor) {
                continue;
            }
            if (limit > 0 && page.samples.size() >= limit) {
                break;
            }
            page.samples.push_back(*std::move(sample));
        }

        // The cursor is set from what the DATABASE returned, not from what
        // survived the exact filter. Otherwise a page whose samples were all
        // trimmed at a boundary would look like the end of the series, and a
        // paged export would stop early and silently.
        if (limit > 0 && seen > limit) {
            page.nextCursor =
                !page.samples.empty() ? page.samples.back().vqt.sourceTime : lastSeen;
        }
        return page;
    });
}

Result<std::vector<AggregateBin>> MongoHistoryStore::readAggregate(
    const AggregateQuery& query) {
    auto client = pool_.acquire();

    // Deliberately computed in process rather than with a $group pipeline. An
    // aggregation pipeline would be faster, and it would also be a SECOND
    // implementation of the aggregate semantics - and the whole reason
    // computeAggregate is a free function is that a UA HA client and the REST
    // API have to get identical numbers. A divergence here would be invisible.
    auto samples = fetchRange(client, query.objectId, query.range);
    if (!samples) {
        return samples.status();
    }
    auto prior = readValueAt(query.objectId, query.range.start);
    if (!prior) {
        return prior.status();
    }
    // readValueAt is inclusive of range.start; a sample exactly there is also in
    // the fetched span, and computeAggregate handles that without double
    // counting (the leading segment has zero width).
    return computeAggregate(*samples, query, *prior);
}

Result<std::optional<HistorySample>> MongoHistoryStore::readValueAt(ObjectId objectId,
                                                                    Timestamp at) {
    auto client = pool_.acquire();
    return guarded(
        "reading a value at an instant", [&]() -> Result<std::optional<HistorySample>> {
            mongocxx::options::find options;
            options.sort(make_document(kvp("_id.t"sv, -1), kvp("_id.ns"sv, -1)));
            // Several samples can share the boundary millisecond, so
            // take a few and pick the newest that is genuinely at or
            // before the instant asked about.
            options.limit(16);

            auto cursor = archive(client).find(
                make_document(kvp("_id.o"sv, static_cast<std::int64_t>(objectId.value())),
                              kvp("_id.t"sv, make_document(kvp("$lte"sv, toDate(at))))),
                options);

            std::optional<HistorySample> best;
            for (const auto& document : cursor) {
                auto sample = codec::decodeSample(document);
                if (!sample) {
                    return sample.status();
                }
                if (sample->vqt.sourceTime > at) {
                    continue;
                }
                if (!best || sample->vqt.sourceTime > best->vqt.sourceTime) {
                    best = *std::move(sample);
                }
            }
            return best;
        });
}

Result<SeriesInfo> MongoHistoryStore::seriesInfo(ObjectId objectId) {
    auto client = pool_.acquire();
    return guarded("reading series info", [&]() -> Result<SeriesInfo> {
        SeriesInfo info;
        info.objectId = objectId;

        const auto filter =
            make_document(kvp("_id.o"sv, static_cast<std::int64_t>(objectId.value())));
        info.sampleCount =
            static_cast<std::uint64_t>(archive(client).count_documents(filter.view()));
        if (info.sampleCount == 0) {
            return info;  // an unarchived tag is empty, not an error
        }

        const auto edge = [&](std::int32_t direction) -> Result<Timestamp> {
            mongocxx::options::find options;
            options.sort(
                make_document(kvp("_id.t"sv, direction), kvp("_id.ns"sv, direction)));
            options.limit(1);
            auto cursor = archive(client).find(filter.view(), options);
            for (const auto& document : cursor) {
                auto sample = codec::decodeSample(document);
                if (!sample) {
                    return sample.status();
                }
                return sample->vqt.sourceTime;
            }
            return Timestamp::none();
        };

        auto first = edge(1);
        if (!first) {
            return first.status();
        }
        auto last = edge(-1);
        if (!last) {
            return last.status();
        }
        info.firstSample = *first;
        info.lastSample = *last;
        return info;
    });
}

Status MongoHistoryStore::erase(ObjectId objectId, TimeRange range) {
    auto client = pool_.acquire();
    return guarded("erasing history", [&]() -> Status {
        // Rounded INWARD, never outward. The stored date is millisecond-
        // resolution, so a range whose bounds fall mid-millisecond cannot be
        // honoured exactly; deleting slightly less than asked is recoverable,
        // deleting a sample the operator did not ask about is not.
        const std::int64_t startMs =
            range.start.toBsonMillis() + (range.start.subMillisecondNanos() > 0 ? 1 : 0);
        const std::int64_t endMs = range.end.toBsonMillis();
        if (startMs >= endMs) {
            return Status::ok();
        }
        archive(client).delete_many(make_document(
            kvp("_id.o"sv, static_cast<std::int64_t>(objectId.value())),
            kvp("_id.t"sv,
                make_document(
                    kvp("$gte"sv,
                        bsoncxx::types::b_date{std::chrono::milliseconds{startMs}}),
                    kvp("$lt"sv,
                        bsoncxx::types::b_date{std::chrono::milliseconds{endMs}})))));
        return Status::ok();
    });
}

Status MongoHistoryStore::flush() {
    // Writes are acknowledged synchronously; there is nothing buffered here. The
    // batching lives in HistoryWriter, one layer up.
    return Status::ok();
}

Status MongoHistoryStore::ensureSchema() {
    auto client = pool_.acquire();
    return guarded("creating history indexes", [&]() -> Status {
        auto collection = archive(client);
        // Every history read is "this tag, over this window". The _id index
        // alone cannot serve it: MongoDB compares a document _id as a whole, so
        // a range on _id.t needs its own index.
        collection.create_index(make_document(kvp("_id.o"sv, 1), kvp("_id.t"sv, 1)));

        if (retention_.count() > 0) {
            // A TTL index needs a top-level date field, which the composite _id
            // is not. Rather than duplicate every timestamp to support it,
            // retention is enforced by the Core calling erase() on a schedule -
            // which also keeps the policy visible and auditable instead of
            // being an invisible background deletion.
            logger().info(
                "history retention of {} s is enforced by scheduled erase(), not a "
                "TTL index",
                retention_.count());
        }
        return Status::ok();
    });
}

}  // namespace

// ---------------------------------------------------------------------------
// MongoRepository
// ---------------------------------------------------------------------------

struct MongoRepository::Impl {
    MongoConfig config;
    std::unique_ptr<mongocxx::pool> pool;
    std::unique_ptr<MongoModelStore> model;
    std::unique_ptr<MongoHistoryStore> history;
    bool changeStreams{false};
};

MongoRepository::MongoRepository() : impl_(std::make_unique<Impl>()) {}

MongoRepository::~MongoRepository() = default;

Result<std::unique_ptr<MongoRepository>> MongoRepository::open(
    const MongoConfig& config) {
    ensureInstance();

    auto repository = std::unique_ptr<MongoRepository>(new MongoRepository());
    repository->impl_->config = config;

    auto setup = guarded("connecting to MongoDB", [&]() -> Status {
        const mongocxx::uri uri{config.uri};
        repository->impl_->pool = std::make_unique<mongocxx::pool>(uri);

        auto client = repository->impl_->pool->acquire();
        // Verified here, not lazily on first use: a misconfigured URI should
        // surface as a startup failure rather than as a confusing error during
        // the first plant read.
        const auto hello =
            (*client)["admin"].run_command(make_document(kvp("hello"sv, 1)));
        // A replica set reports its name; a standalone mongod does not. The
        // difference decides whether Connectors get live config pushes or have
        // to poll configVersion, so it is recorded rather than assumed.
        repository->impl_->changeStreams = static_cast<bool>(hello.view()["setName"]);
        return Status::ok();
    });
    if (!setup) {
        return setup;
    }

    repository->impl_->model = std::make_unique<MongoModelStore>(
        *repository->impl_->pool, config.database, repository->impl_->changeStreams);
    repository->impl_->history = std::make_unique<MongoHistoryStore>(
        *repository->impl_->pool, config.database, config.retention);

    if (config.manageSchema) {
        if (const auto status = repository->impl_->model->ensureSchema(); !status) {
            return status;
        }
        if (const auto status = repository->impl_->history->ensureSchema(); !status) {
            return status;
        }
    }

    if (!repository->impl_->changeStreams) {
        logger().warn(
            "connected to a standalone mongod: model change streams are unavailable, "
            "so Connectors will have to poll configVersion for configuration changes");
    }

    return repository;
}

ModelStore& MongoRepository::model() noexcept {
    return *impl_->model;
}

HistoryStore& MongoRepository::history() noexcept {
    return *impl_->history;
}

Status MongoRepository::ping() {
    return guarded("pinging MongoDB", [&]() -> Status {
        auto client = impl_->pool->acquire();
        (*client)[impl_->config.database].run_command(make_document(kvp("ping"sv, 1)));
        return Status::ok();
    });
}

bool MongoRepository::supportsChangeStreams() const noexcept {
    return impl_->changeStreams;
}

Status MongoRepository::dropAll() {
    return guarded("dropping repository collections", [&]() -> Status {
        auto client = impl_->pool->acquire();
        auto database = (*client)[impl_->config.database];
        database[kModelCollection].delete_many(make_document());
        database[kCounterCollection].delete_many(make_document());
        database[kHistoryCollection].delete_many(make_document());
        return Status::ok();
    });
}

}  // namespace otgate::repository
