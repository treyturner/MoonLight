/// @module DeviceGroupSync
/// @also SharedControls, DeviceGroup, Drivers
///
/// Group changes and shared controls arrive on the same socket. The frame boundary handles them in order.

#include "doctest.h"
#include "core/module/Scheduler.h"
#include "core/services/OscPacket.h"
#include "core/system/DeviceGroupSync.h"
#include "core/system/Devices.h"
#include "core/util/ClockSync.h"
#include "light/drivers/Drivers.h"
#include "platform/platform_clock.h"   // setTestNowMs

#include <cstring>
#include <string>
#include <vector>

using namespace mm;

namespace {
/// A receiver with a fixed sequence of datagrams, one per read.
struct Inbox : DeviceGroupSync {
    using DeviceGroupSync::DeviceGroupSync;
    void transmit(const uint8_t*, size_t) override {}
    std::vector<std::vector<uint8_t>> packets;
    size_t next = 0;
    int readDatagram(uint8_t* data, size_t cap) override {
        if (next >= packets.size()) return -1;
        const auto& p = packets[next++];
        REQUIRE(p.size() <= cap);
        std::memcpy(data, p.data(), p.size());
        return static_cast<int>(p.size());
    }
};

/// A member on the fleet clock with the global brightness control.
struct GroupReceiver {
    Scheduler scheduler;
    Devices* devices = new Devices;
    Drivers* drivers = new Drivers;
    DeviceGroup* group = new DeviceGroup;
    Inbox sync{*devices};
    char saved[256] = "";
    GroupReceiver() {
        platform::setTestNowMs(1000);
        devices->setName("Devices");
        drivers->setName("Drivers");
        scheduler.addModule(devices);
        scheduler.addModule(drivers);
        scheduler.setup();
        devices->addChild(group);
        group->setName("Stage");
        group->setup();
        sync.tick(*devices, saved, sizeof(saved));
        ClockDiscipline clock;
        clock.steer(static_cast<int64_t>(platform::uptimeUs()), 0);
        FleetTime::publish(clock);
    }
    ~GroupReceiver() {
        sync.close();
        scheduler.release();
        FleetTime::reset();
        platform::setTestNowMs(0);
    }
    std::vector<uint8_t> brightness() const {
        std::vector<uint8_t> p(160);
        osc::Writer w(p.data(), p.size(), SharedControls::kValuesAddress, ",sisihi");
        w.str(group->groupId());
        w.i32(0);
        w.str("Drivers.brightness");
        w.i32(77);
        w.i64(uint64_t{6000} << 16);
        w.i32(7);
        p.resize(w.size());
        return p;
    }
};
}

TEST_CASE("timed brightness behind a group definition still applies at its deadline") {
    GroupReceiver m;
    auto& sync = m.sync;
    const auto initial = m.drivers->brightness;
    std::vector<uint8_t> definition(1472), bundle(256);
    definition.resize(m.group->writeChunk(definition.data(), definition.size(), 0, 16));
    const auto p = m.brightness();
    const auto due = FleetTime::nowUs() + DeviceGroupSync::kApplyLeadUs;
    bundle.resize(osc::writeBundle(bundle.data(), bundle.size(), osc::timetagOfUs(due), p.data(), p.size()));
    sync.packets = {definition, bundle};
    REQUIRE(sync.receive(*m.devices));
    CHECK(sync.next == 1);
    SUBCASE("the next boundary drains both packets") {
        sync.resume(*m.devices);
    }
    SUBCASE("a busy boundary leaves the request for the next read") {
        platform::setTestNowMs(1020);
        REQUIRE(sync.receive(*m.devices));
        sync.resume(*m.devices);
    }
    SUBCASE("the one-second tick drains them before the callback runs") {
        sync.tick(*m.devices, m.saved, sizeof(m.saved));
        sync.packets.push_back(definition);
        sync.resume(*m.devices);
        sync.packets.pop_back();
    }
    CHECK(sync.next == 2);
    platform::setTestNowMs(1080);
    CHECK_FALSE(sync.receive(*m.devices));
    CHECK(m.drivers->brightness == initial);
    platform::setTestNowMs(1100);
    CHECK_FALSE(sync.receive(*m.devices));
    CHECK(m.drivers->brightness == 77);
}

TEST_CASE("a deletion precedes the value behind it and waits for the frame boundary") {
    GroupReceiver m;
    auto& sync = m.sync;
    const auto initial = m.drivers->brightness;
    const std::string id = m.group->groupId();
    std::vector<uint8_t> deletion(128);
    osc::Writer w(deletion.data(), deletion.size(), DeviceGroupSync::kDeletedAddress, ",shi");
    w.str(id.c_str());
    w.i64(uint64_t{5000} << 16);
    w.i32(7);
    deletion.resize(w.size());
    sync.packets = {deletion, m.brightness()};
    REQUIRE(sync.receive(*m.devices));
    CHECK_FALSE(sync.deleted(id.c_str()));
    CHECK(m.devices->childCount() == 1);
    sync.resume(*m.devices);
    CHECK(sync.next == 2);
    CHECK(sync.deleted(id.c_str()));
    CHECK(m.devices->childCount() == 0);
    CHECK(m.drivers->brightness == initial);
}
