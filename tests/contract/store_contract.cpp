#include "contract/store_contract.hpp"

#include <algorithm>
#include <optional>
#include <utility>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

namespace otgate::test {

using Catch::Approx;
using repository::Aggregate;
using repository::AggregateQuery;
using repository::HistorySample;
using repository::HistoryStore;
using repository::ModelQuery;
using repository::ModelStore;
using repository::RawQuery;

// ---------------------------------------------------------------------------
// Fixture helpers
// ---------------------------------------------------------------------------

ObjectPath path(std::string_view text) {
    auto parsed = ObjectPath::parse(text);
    REQUIRE(parsed.hasValue());
    return std::move(parsed).value();
}

Object object(ObjectKind kind, std::string_view pathText, ObjectId parent) {
    Object obj;
    obj.kind = kind;
    obj.path = path(pathText);
    obj.parent = parent;
    return obj;
}

Object connectorObject(std::string_view pathText, ObjectId parent) {
    auto conn = object(ObjectKind::Connector, pathText, parent);
    conn.setProperty("hostname", Variant::fromString("plant-gw-01"));
    return conn;
}

Timestamp at(std::int64_t second) {
    return Timestamp{std::chrono::seconds{kTestEpochSeconds + second}};
}

HistorySample sample(ObjectId id, std::int64_t second, double value, StatusCode quality) {
    VQT vqt;
    vqt.value = Variant::fromDouble(value);
    vqt.quality = quality;
    vqt.sourceTime = at(second);
    vqt.serverTime = vqt.sourceTime;
    return HistorySample{id, vqt};
}

Status writeAll(HistoryStore& store, const std::vector<HistorySample>& samples) {
    return store.write(samples);
}

Tree::Tree(ModelStore& target) : store(target) {
    auto id = store.create(object(ObjectKind::Core, "/Core1"));
    REQUIRE(id.hasValue());
    core = *id;

    id = store.create(connectorObject("/Core1/Conn1", core));
    REQUIRE(id.hasValue());
    connector = *id;

    auto ds = object(ObjectKind::Datasource, "/Core1/Conn1/Plc1", connector);
    ds.setProperty("driver", Variant::fromString("modbus"));
    ds.setProperty("endpoint", Variant::fromString("tcp://10.0.0.5:502"));
    id = store.create(ds);
    REQUIRE(id.hasValue());
    datasource = *id;
}

Object Tree::sourceItem(std::string_view name, std::string_view address) const {
    auto item = object(ObjectKind::SourceItem, "/Core1/Conn1/Plc1/" + std::string{name},
                       datasource);
    item.setProperty("address", Variant::fromString(std::string{address}));
    return item;
}

namespace contract {
namespace {

/// How many objects the store holds, via the interface rather than a backend's
/// own counter - the contract has to be checkable against both.
[[nodiscard]] std::size_t objectCount(ModelStore& store) {
    const auto all = store.query(ModelQuery{});
    REQUIRE(all.hasValue());
    return all->size();
}

}  // namespace

// ---------------------------------------------------------------------------
// ModelStore
// ---------------------------------------------------------------------------

void creationAssignsIdsAndVersions(ModelStore& store) {
    const Tree tree{store};

    // Ids are distinct and never zero.
    REQUIRE(tree.core.isValid());
    REQUIRE(tree.connector.isValid());
    REQUIRE(tree.datasource.isValid());
    REQUIRE(tree.core != tree.connector);
    REQUIRE(tree.connector != tree.datasource);

    // configVersion advances with each change.
    const auto version = store.currentConfigVersion();
    REQUIRE(version.hasValue());
    REQUIRE(*version == 3);

    // The parent records the child.
    const auto kids = store.children(tree.connector);
    REQUIRE(kids.hasValue());
    REQUIRE(kids->size() == 1);
    REQUIRE((*kids)[0].id == tree.datasource);

    // Supplied children are ignored: the tree is derived from parent links, not
    // declared, so the two representations cannot disagree.
    auto rogue = object(ObjectKind::Folder, "/Core1/Conn1/Rogue", tree.connector);
    rogue.children.emplace_back(9999);
    const auto id = store.create(rogue);
    REQUIRE(id.hasValue());
    const auto stored = store.get(*id);
    REQUIRE(stored.hasValue());
    REQUIRE(stored->children.empty());
}

void pathNamespaceStaysUnambiguous(ModelStore& store) {
    const Tree tree{store};

    // Two objects cannot share a path: the UI addresses by path, so a duplicate
    // would make every lookup a coin flip. The duplicate is otherwise entirely
    // valid, so the only reason it can fail is the path itself.
    {
        auto twin = object(ObjectKind::Datasource, "/Core1/Conn1/Plc1", tree.connector);
        twin.setProperty("driver", Variant::fromString("modbus"));
        const auto dup = store.create(twin);
        REQUIRE_FALSE(dup.hasValue());
        REQUIRE(dup.code() == StatusCode::BadAlreadyExists);
    }

    // When an object is BOTH malformed and destined for an occupied path, the
    // malformed-ness is reported: a missing required property is a programming
    // error, and fixing only the path would still leave it unacceptable. Both
    // backends have to agree on that, which is why it is asserted rather than
    // left to whichever check each happens to run first.
    {
        const auto invalid = store.create(
            object(ObjectKind::Datasource, "/Core1/Conn1/Plc1", tree.connector));
        REQUIRE_FALSE(invalid.hasValue());
        REQUIRE(invalid.code() == StatusCode::BadConfigurationError);
    }

    // A path must sit under its declared parent.
    const auto mismatch = store.create(
        object(ObjectKind::Datasource, "/Core1/Elsewhere/Plc2", tree.connector));
    REQUIRE_FALSE(mismatch.hasValue());
    REQUIRE(mismatch.code() == StatusCode::BadInvalidArgument);

    // A parentless object must be at the top level, or it is a dangling subtree.
    const auto orphan = store.create(object(ObjectKind::Folder, "/A/B/C"));
    REQUIRE_FALSE(orphan.hasValue());
    REQUIRE(orphan.code() == StatusCode::BadInvalidArgument);

    // An unknown parent is rejected.
    const auto dangling =
        store.create(object(ObjectKind::Folder, "/Core1/Ghost/Thing", ObjectId{4242}));
    REQUIRE_FALSE(dangling.hasValue());
    REQUIRE(dangling.code() == StatusCode::BadNodeIdUnknown);
}

void containmentRulesEnforcedOnCreate(ModelStore& store) {
    const Tree tree{store};

    // A Datasource may not hang off a Core directly.
    REQUIRE_FALSE(store.create(object(ObjectKind::Datasource, "/Core1/Direct", tree.core))
                      .hasValue());

    // Nothing nests under a SourceItem: it maps to one device address, so a
    // child of one would have no address to resolve against.
    const auto item = store.create(tree.sourceItem("Temp", "40001"));
    REQUIRE(item.hasValue());
    REQUIRE_FALSE(
        store.create(object(ObjectKind::Variable, "/Core1/Conn1/Plc1/Temp/Sub", *item))
            .hasValue());
}

void updateChangesConfigurationNotIdentity(ModelStore& store) {
    const Tree tree{store};
    const auto id = store.create(tree.sourceItem("Temp", "40001"));
    REQUIRE(id.hasValue());

    auto item = store.get(*id);
    REQUIRE(item.hasValue());
    const auto originalVersion = item->configVersion;

    // The kind cannot change: every containment decision already made about the
    // subtree was made against the old one.
    {
        Object retyped = *item;
        retyped.kind = ObjectKind::Variable;
        REQUIRE(store.update(retyped).code() == StatusCode::BadInvalidArgument);
    }

    // Nor the path - that is move()'s job, because it has to rewrite descendants.
    {
        Object moved = *item;
        moved.path = path("/Core1/Conn1/Plc1/Renamed");
        REQUIRE(store.update(moved).code() == StatusCode::BadInvalidArgument);
    }

    // Updating something that does not exist is an error, not a create.
    {
        Object ghost = *item;
        ghost.id = ObjectId{9999};
        REQUIRE(store.update(ghost).code() == StatusCode::BadNodeIdUnknown);
    }

    // Properties and description are replaced, and the version is bumped.
    item->description = "reactor inlet temperature";
    item->setProperty("address", Variant::fromString("40002"));
    REQUIRE(store.update(*item).isGood());

    const auto reread = store.get(*id);
    REQUIRE(reread.hasValue());
    REQUIRE(reread->description == "reactor inlet temperature");
    REQUIRE(reread->stringProperty("address") == "40002");
    REQUIRE(reread->configVersion > originalVersion);
    REQUIRE(reread->kind == ObjectKind::SourceItem);
    REQUIRE(reread->path == path("/Core1/Conn1/Plc1/Temp"));
}

void runtimeStateDoesNotBumpConfigVersion(ModelStore& store) {
    // A device that flaps between Operational and Faulted every few seconds must
    // not trigger a configuration push to every Connector on each transition.
    const Tree tree{store};
    const auto before = store.currentConfigVersion();
    REQUIRE(before.hasValue());

    REQUIRE(store.setState(tree.datasource, ObjectState::Faulted, "connection refused")
                .isGood());

    const auto after = store.currentConfigVersion();
    REQUIRE(after.hasValue());
    REQUIRE(*after == *before);

    const auto stored = store.get(tree.datasource);
    REQUIRE(stored.hasValue());
    REQUIRE(stored->state == ObjectState::Faulted);
    REQUIRE(stored->statusDetail == "connection refused");

    // Setting state on something that does not exist is still an error.
    REQUIRE(store.setState(ObjectId{9999}, ObjectState::Operational, "").code() ==
            StatusCode::BadNodeIdUnknown);
}

void deleteRefusesToOrphanASubtree(ModelStore& store) {
    const Tree tree{store};
    const auto item = store.create(tree.sourceItem("Temp", "40001"));
    REQUIRE(item.hasValue());

    // Without recursive it fails and changes nothing: orphaning a subtree would
    // leave objects the namespace cannot reach while the historian keeps writing
    // to them.
    REQUIRE(store.remove(tree.datasource, false).code() == StatusCode::BadInvalidState);
    REQUIRE(store.get(tree.datasource).hasValue());
    REQUIRE(store.get(*item).hasValue());

    // A leaf deletes without recursive.
    REQUIRE(store.remove(*item, false).isGood());
    REQUIRE(objectCount(store) == 3);

    // With recursive the whole subtree goes, paths included.
    REQUIRE(store.create(tree.sourceItem("Temp", "40001")).hasValue());
    REQUIRE(store.remove(tree.datasource, true).isGood());
    REQUIRE_FALSE(store.get(tree.datasource).hasValue());

    // The path index must be cleared too, or the name stays unusable.
    const auto free = store.exists(path("/Core1/Conn1/Plc1/Temp"));
    REQUIRE(free.hasValue());
    REQUIRE_FALSE(*free);

    // And the parent must no longer claim it as a child.
    const auto kids = store.children(tree.connector);
    REQUIRE(kids.hasValue());
    REQUIRE(kids->empty());

    REQUIRE(store.remove(ObjectId{9999}, false).code() == StatusCode::BadNodeIdUnknown);
}

void moveRewritesDescendantPathsAndKeepsIds(ModelStore& store) {
    // The reason history is keyed on id: renaming a plant area is routine work
    // and must not disturb the archive.
    const Tree tree{store};
    const auto item = store.create(tree.sourceItem("Temp", "40001"));
    REQUIRE(item.hasValue());

    // Moving onto an occupied path is refused.
    const auto taken =
        store.create(object(ObjectKind::Folder, "/Core1/Conn1/Taken", tree.connector));
    REQUIRE(taken.hasValue());
    REQUIRE(store.move(tree.datasource, path("/Core1/Conn1/Taken")).code() ==
            StatusCode::BadAlreadyExists);

    // Moving a subtree beneath itself is refused: it would make a cycle.
    REQUIRE(store.move(tree.datasource, path("/Core1/Conn1/Plc1/Inner")).code() ==
            StatusCode::BadInvalidArgument);

    // Containment is re-checked at the destination - legal where it was, illegal
    // where it is going.
    REQUIRE(
        store.create(object(ObjectKind::Folder, "/Core1/Area", tree.core)).hasValue());
    REQUIRE_FALSE(store.move(tree.datasource, path("/Core1/Area/Plc1")).isGood());

    // A rename carries the subtree.
    REQUIRE(store.move(tree.datasource, path("/Core1/Conn1/Reactor")).isGood());

    const auto moved = store.get(tree.datasource);
    REQUIRE(moved.hasValue());
    REQUIRE(moved->path == path("/Core1/Conn1/Reactor"));

    const auto child = store.get(*item);
    REQUIRE(child.hasValue());
    REQUIRE(child->id == *item);  // unchanged, which is the whole point
    REQUIRE(child->path == path("/Core1/Conn1/Reactor/Temp"));

    REQUIRE(store.getByPath(path("/Core1/Conn1/Reactor/Temp")).hasValue());
    REQUIRE_FALSE(store.getByPath(path("/Core1/Conn1/Plc1/Temp")).hasValue());

    // Re-parenting updates both parents' child lists.
    const auto conn2 = store.create(connectorObject("/Core1/Conn2", tree.core));
    REQUIRE(conn2.hasValue());
    REQUIRE(store.move(tree.datasource, path("/Core1/Conn2/Reactor")).isGood());

    const auto oldKids = store.children(tree.connector);
    REQUIRE(oldKids.hasValue());
    REQUIRE(oldKids->size() == 1);  // only the Taken folder is left under Conn1
    REQUIRE((*oldKids)[0].id == *taken);

    const auto newKids = store.children(*conn2);
    REQUIRE(newKids.hasValue());
    REQUIRE(newKids->size() == 1);
    REQUIRE((*newKids)[0].id == tree.datasource);

    const auto reparented = store.get(tree.datasource);
    REQUIRE(reparented.hasValue());
    REQUIRE(reparented->parent == *conn2);
}

void queriesAndTraversal(ModelStore& store) {
    const Tree tree{store};
    REQUIRE(store.create(tree.sourceItem("Temp", "40001")).hasValue());
    REQUIRE(store.create(tree.sourceItem("Press", "40002")).hasValue());

    // subtree returns the root and its descendants in hierarchy order.
    const auto nodes = store.subtree(path("/Core1/Conn1"));
    REQUIRE(nodes.hasValue());
    REQUIRE(nodes->size() == 4);  // Conn1, Plc1, Press, Temp
    REQUIRE((*nodes)[0].path == path("/Core1/Conn1"));
    REQUIRE(std::ranges::is_sorted(*nodes, {}, &Object::path));

    {
        ModelQuery q;
        q.kind = ObjectKind::SourceItem;
        const auto found = store.query(q);
        REQUIRE(found.hasValue());
        REQUIRE(found->size() == 2);
    }
    {
        // Archivability is what the Core uses to decide what to historise, so it
        // has to be queryable without the caller restating the kind list.
        ModelQuery q;
        q.archivable = true;
        const auto found = store.query(q);
        REQUIRE(found.hasValue());
        REQUIRE(found->size() == 2);  // the two SourceItems; services are not
    }
    {
        // What the Core pushes to one Connector on a session.
        ModelQuery q;
        q.connector = tree.connector;
        const auto found = store.query(q);
        REQUIRE(found.hasValue());
        REQUIRE(found->size() == 4);  // the Connector itself and all beneath it
    }
    {
        // `under` is inclusive of the path itself.
        ModelQuery q;
        q.under = path("/Core1/Conn1/Plc1");
        const auto found = store.query(q);
        REQUIRE(found.hasValue());
        REQUIRE(found->size() == 3);
    }
    {
        // Two subtree predicates must intersect, not overwrite each other.
        ModelQuery q;
        q.under = path("/Core1/Conn1/Plc1");
        q.connector = tree.connector;
        const auto found = store.query(q);
        REQUIRE(found.hasValue());
        REQUIRE(found->size() == 3);
    }
    {
        ModelQuery q;
        q.kind = ObjectKind::SourceItem;
        q.limit = 1;
        const auto found = store.query(q);
        REQUIRE(found.hasValue());
        REQUIRE(found->size() == 1);
        // Truncation is deterministic because the result is path-ordered.
        REQUIRE((*found)[0].path == path("/Core1/Conn1/Plc1/Press"));
    }

    // A missing root is an error rather than an empty result: "no such subtree"
    // and "an empty subtree" are different answers for a UI tree.
    REQUIRE_FALSE(store.subtree(path("/Nope")).hasValue());
    REQUIRE_FALSE(store.children(ObjectId{9999}).hasValue());
}

// ---------------------------------------------------------------------------
// HistoryStore
// ---------------------------------------------------------------------------

void writesAreIdempotentPerSourceTimestamp(HistoryStore& store) {
    // Store-and-forward replays after a reconnect and the Connector cannot know
    // how much of its last batch landed. Without idempotence a backfill
    // duplicates samples and every aggregate over that window is wrong.
    const ObjectId tag{7};
    const std::vector<HistorySample> batch{sample(tag, 10, 1.0), sample(tag, 20, 2.0)};

    REQUIRE(writeAll(store, batch).isGood());
    REQUIRE(writeAll(store, batch).isGood());

    const auto info = store.seriesInfo(tag);
    REQUIRE(info.hasValue());
    REQUIRE(info->sampleCount == 2);

    // An overlapping replay - the realistic shape, where a Connector resends the
    // tail of what it already sent plus new values.
    REQUIRE(writeAll(store, {sample(tag, 20, 2.0), sample(tag, 30, 3.0)}).isGood());
    const auto after = store.seriesInfo(tag);
    REQUIRE(after.hasValue());
    REQUIRE(after->sampleCount == 3);

    // A replay carrying a corrected value wins, so both backends answer the same
    // way rather than one keeping the original.
    REQUIRE(writeAll(store, {sample(tag, 20, 99.0)}).isGood());
    const auto latest = store.readValueAt(tag, at(20));
    REQUIRE(latest.hasValue());
    REQUIRE(latest->has_value());
    REQUIRE(*(*latest)->vqt.value.numericValue() == Approx(99.0));

    const auto unchanged = store.seriesInfo(tag);
    REQUIRE(unchanged.hasValue());
    REQUIRE(unchanged->sampleCount == 3);
}

void rejectsSamplesItCannotPlace(HistoryStore& store) {
    REQUIRE(writeAll(store, {sample(ObjectId{}, 10, 1.0)}).code() ==
            StatusCode::BadInvalidArgument);

    // A timeless sample cannot be placed on a trend and would collide with every
    // other timeless sample for the tag.
    auto timeless = sample(ObjectId{1}, 10, 1.0);
    timeless.vqt.sourceTime = Timestamp::none();
    REQUIRE(writeAll(store, {timeless}).code() == StatusCode::BadInvalidTimestamp);

    // An empty batch is a no-op, not an error: a poll cycle with nothing to
    // report is normal.
    REQUIRE(writeAll(store, {}).isGood());
}

void rawReadsPageWithoutSliding(HistoryStore& store) {
    const ObjectId tag{7};
    std::vector<HistorySample> samples;
    samples.reserve(10);
    for (std::int64_t i = 0; i < 10; ++i) {
        samples.push_back(sample(tag, i, static_cast<double>(i)));
    }
    REQUIRE(writeAll(store, samples).isGood());

    {
        // The range is half-open.
        RawQuery q;
        q.objectId = tag;
        q.range = TimeRange{at(2), at(5)};
        const auto page = store.readRaw(q);
        REQUIRE(page.hasValue());
        REQUIRE(page->samples.size() == 3);  // 2, 3, 4
        REQUIRE(page->samples.front().vqt.sourceTime == at(2));
        REQUIRE(page->samples.back().vqt.sourceTime == at(4));
    }

    {
        // A cursor continues exactly where the last page stopped. An offset would
        // slide under a series that is still being written.
        RawQuery q;
        q.objectId = tag;
        q.range = TimeRange{at(0), at(10)};
        q.limit = 4;

        std::vector<std::int64_t> collected;
        std::optional<Timestamp> cursor;
        int pages = 0;
        for (;;) {
            q.after = cursor;
            const auto page = store.readRaw(q);
            REQUIRE(page.hasValue());
            for (const auto& s : page->samples) {
                collected.push_back(s.vqt.sourceTime.seconds());
            }
            cursor = page->nextCursor;
            ++pages;
            REQUIRE(pages < 10);  // no infinite paging
            if (!cursor.has_value()) {
                break;
            }
        }

        REQUIRE(collected.size() == 10);
        REQUIRE(std::ranges::is_sorted(collected));
        REQUIRE(std::ranges::adjacent_find(collected) == collected.end());
    }

    {
        // Descending is for the UI, which wants the newest values immediately.
        RawQuery q;
        q.objectId = tag;
        q.range = TimeRange{at(0), at(10)};
        q.descending = true;
        q.limit = 3;
        const auto page = store.readRaw(q);
        REQUIRE(page.hasValue());
        REQUIRE(page->samples.size() == 3);
        REQUIRE(page->samples[0].vqt.sourceTime == at(9));
        REQUIRE(page->samples[2].vqt.sourceTime == at(7));
        REQUIRE(page->nextCursor == at(7));
    }

    {
        // Paging backwards must also cover the series exactly once.
        RawQuery q;
        q.objectId = tag;
        q.range = TimeRange{at(0), at(10)};
        q.descending = true;
        q.limit = 3;

        std::vector<std::int64_t> collected;
        std::optional<Timestamp> cursor;
        int pages = 0;
        for (;;) {
            q.after = cursor;
            const auto page = store.readRaw(q);
            REQUIRE(page.hasValue());
            for (const auto& s : page->samples) {
                collected.push_back(s.vqt.sourceTime.seconds());
            }
            cursor = page->nextCursor;
            ++pages;
            REQUIRE(pages < 10);
            if (!cursor.has_value()) {
                break;
            }
        }

        REQUIRE(collected.size() == 10);
        REQUIRE(std::ranges::adjacent_find(collected) == collected.end());
    }

    {
        // An unarchived tag is empty, not an error.
        RawQuery q;
        q.objectId = ObjectId{999};
        q.range = TimeRange{at(0), at(10)};
        const auto page = store.readRaw(q);
        REQUIRE(page.hasValue());
        REQUIRE(page->samples.empty());
        REQUIRE_FALSE(page->nextCursor.has_value());
    }
}

void badSamplesAreHiddenFromTrends(HistoryStore& store) {
    const ObjectId tag{7};
    REQUIRE(writeAll(store, {sample(tag, 1, 1.0),
                             sample(tag, 2, 2.0, StatusCode::BadDeviceFailure),
                             sample(tag, 3, 3.0)})
                .isGood());

    RawQuery q;
    q.objectId = tag;
    q.range = TimeRange{at(0), at(10)};

    // A trend should not plot a reading the device disowned.
    const auto trend = store.readRaw(q);
    REQUIRE(trend.hasValue());
    REQUIRE(trend->samples.size() == 2);

    // Diagnostics can ask for them.
    q.includeBad = true;
    const auto all = store.readRaw(q);
    REQUIRE(all.hasValue());
    REQUIRE(all->samples.size() == 3);
}

void readValueAtFindsTheHeldValue(HistoryStore& store) {
    const ObjectId tag{7};
    REQUIRE(writeAll(store, {sample(tag, 10, 1.0), sample(tag, 20, 2.0)}).isGood());

    {
        const auto found = store.readValueAt(tag, at(20));
        REQUIRE(found.hasValue());
        REQUIRE(found->has_value());
        REQUIRE((*found)->vqt.sourceTime == at(20));
    }
    {
        // Between samples it returns the earlier one: industrial values are
        // stepped, not interpolated.
        const auto found = store.readValueAt(tag, at(15));
        REQUIRE(found.hasValue());
        REQUIRE(found->has_value());
        REQUIRE((*found)->vqt.sourceTime == at(10));
    }
    {
        // Before the series starts there is nothing to return.
        const auto found = store.readValueAt(tag, at(5));
        REQUIRE(found.hasValue());
        REQUIRE_FALSE(found->has_value());
    }
    {
        const auto found = store.readValueAt(ObjectId{999}, at(20));
        REQUIRE(found.hasValue());
        REQUIRE_FALSE(found->has_value());
    }
}

void aggregateReadsUseTheLeadingEdge(HistoryStore& store) {
    // The store has to supply computeAggregate with the sample BEFORE the
    // window, or every windowed TimeAverage over exception-reported data starts
    // from a hole.
    const ObjectId tag{7};
    REQUIRE(writeAll(store, {sample(tag, 0, 100.0), sample(tag, 150, 0.0)}).isGood());

    AggregateQuery q;
    q.objectId = tag;
    q.range = TimeRange{at(100), at(200)};
    q.aggregate = Aggregate::TimeAverage;

    const auto bins = store.readAggregate(q);
    REQUIRE(bins.hasValue());
    REQUIRE(bins->size() == 1);
    REQUIRE((*bins)[0].value.has_value());
    // 100 held for the first 50 s of the window, 0 for the last 50 s.
    REQUIRE(*(*bins)[0].value == Approx(50.0));
    REQUIRE((*bins)[0].quality == StatusCode::Good);

    // Binned, the carry has to roll from one bin into the next.
    q.interval = std::chrono::seconds{50};
    const auto binned = store.readAggregate(q);
    REQUIRE(binned.hasValue());
    REQUIRE(binned->size() == 2);
    REQUIRE(*(*binned)[0].value == Approx(100.0));
    REQUIRE(*(*binned)[1].value == Approx(0.0));
}

void seriesInfoAndErase(HistoryStore& store) {
    const ObjectId tag{7};
    REQUIRE(writeAll(store,
                     {sample(tag, 10, 1.0), sample(tag, 20, 2.0), sample(tag, 30, 3.0)})
                .isGood());

    {
        const auto info = store.seriesInfo(tag);
        REQUIRE(info.hasValue());
        REQUIRE(info->sampleCount == 3);
        REQUIRE(info->firstSample == at(10));
        REQUIRE(info->lastSample == at(30));
    }
    {
        // An unarchived tag reports an empty series, not an error.
        const auto info = store.seriesInfo(ObjectId{999});
        REQUIRE(info.hasValue());
        REQUIRE(info->sampleCount == 0);
        REQUIRE(info->firstSample.isNone());
    }

    // erase removes a half-open range.
    REQUIRE(store.erase(tag, TimeRange{at(10), at(30)}).isGood());
    const auto info = store.seriesInfo(tag);
    REQUIRE(info.hasValue());
    REQUIRE(info->sampleCount == 1);
    REQUIRE(info->firstSample == at(30));

    REQUIRE(store.erase(ObjectId{999}, TimeRange{at(0), at(100)}).isGood());
    REQUIRE(store.flush().isGood());
}

}  // namespace contract
}  // namespace otgate::test
