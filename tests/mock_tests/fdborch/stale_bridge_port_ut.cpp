#include "../ut_helper.h"
#include "../mock_orchagent_main.h"
#include "../mock_table.h"
#include "port.h"
#define private public // Need to modify internal cache
#include "portsorch.h"
#include "fdborch.h"
#include "crmorch.h"
#undef private

/*
 * Tests for stale bridge port OID handling during LAG member transitions.
 *
 * When a LAG member is removed, the Broadcom SAI can invalidate a bridge port
 * OID below orchagent without calling removeBridgePort(). A burst of FDB
 * AGED/MOVE events then arrives referencing that dead OID. Before the fix,
 * orchagent silently dropped every event, leaving ghost entries in its internal
 * FDB map while the ASIC had already removed them — causing software/ASIC state
 * divergence and a traffic blackhole.
 *
 * Fix: on AGED or MOVE events where bridge_port_id cannot be resolved,
 * remove the stale entry from orchagent's cache instead of dropping silently.
 */

#define ETH0  "Ethernet0"
#define ETH1  "Ethernet1"
#define VLAN40 "Vlan40"

extern CrmOrch *gCrmOrch;

namespace fdb_stale_bridge_port_test
{

struct FdbOrchTest : public ::testing::Test
{
    std::shared_ptr<swss::DBConnector> m_config_db;
    std::shared_ptr<swss::DBConnector> m_app_db;
    std::shared_ptr<swss::DBConnector> m_state_db;
    std::shared_ptr<swss::DBConnector> m_asic_db;
    std::shared_ptr<swss::DBConnector> m_chassis_app_db;
    std::shared_ptr<PortsOrch>         m_portsOrch;
    std::shared_ptr<FdbOrch>           m_fdborch;

    virtual void SetUp() override
    {
        testing_db::reset();

        map<string, string> profile = {
            { "SAI_VS_SWITCH_TYPE", "SAI_VS_SWITCH_TYPE_BCM56850" },
            { "KV_DEVICE_MAC_ADDRESS", "20:03:04:05:06:00" }
        };

        ut_helper::initSaiApi(profile);

        sai_attribute_t attr;
        attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
        attr.value.booldata = true;
        auto status = sai_switch_api->create_switch(&gSwitchId, 1, &attr);
        ASSERT_EQ(status, SAI_STATUS_SUCCESS);

        m_config_db      = std::make_shared<swss::DBConnector>("CONFIG_DB", 0);
        m_app_db         = std::make_shared<swss::DBConnector>("APPL_DB", 0);
        m_state_db       = std::make_shared<swss::DBConnector>("STATE_DB", 0);
        m_asic_db        = std::make_shared<swss::DBConnector>("ASIC_DB", 0);

        TableConnector stateDbSwitchTable(m_state_db.get(), "SWITCH_CAPABILITY");
        TableConnector app_switch_table(m_app_db.get(), APP_SWITCH_TABLE_NAME);
        TableConnector conf_asic_sensors(m_config_db.get(), CFG_ASIC_SENSORS_TABLE_NAME);

        vector<TableConnector> switch_tables = { conf_asic_sensors, app_switch_table };

        ASSERT_EQ(gSwitchOrch, nullptr);
        gSwitchOrch = new SwitchOrch(m_app_db.get(), switch_tables, stateDbSwitchTable);

        const int portsorch_base_pri = 40;
        vector<table_name_with_pri_t> ports_tables = {
            { APP_PORT_TABLE_NAME,        portsorch_base_pri + 5 },
            { APP_VLAN_TABLE_NAME,        portsorch_base_pri + 2 },
            { APP_VLAN_MEMBER_TABLE_NAME, portsorch_base_pri     },
            { APP_LAG_TABLE_NAME,         portsorch_base_pri + 4 },
            { APP_LAG_MEMBER_TABLE_NAME,  portsorch_base_pri     }
        };

        m_portsOrch = std::make_shared<PortsOrch>(
            m_app_db.get(), m_state_db.get(), ports_tables, m_chassis_app_db.get());

        ASSERT_EQ(gCrmOrch, nullptr);
        gCrmOrch = new CrmOrch(m_config_db.get(), CFG_CRM_TABLE_NAME);

        VxlanTunnelOrch *vxlan_tunnel_orch = new VxlanTunnelOrch(
            m_state_db.get(), m_app_db.get(), APP_VXLAN_TUNNEL_TABLE_NAME);
        gDirectory.set(vxlan_tunnel_orch);

        vector<table_name_with_pri_t> app_fdb_tables = {
            { APP_FDB_TABLE_NAME,       FdbOrch::fdborch_pri },
            { APP_VXLAN_FDB_TABLE_NAME, FdbOrch::fdborch_pri },
            { APP_MCLAG_FDB_TABLE_NAME, FdbOrch::fdborch_pri }
        };

        TableConnector stateDbFdb(m_state_db.get(), STATE_FDB_TABLE_NAME);
        TableConnector stateMclagDbFdb(m_state_db.get(), STATE_MCLAG_REMOTE_FDB_TABLE_NAME);

        m_fdborch = std::make_shared<FdbOrch>(
            m_app_db.get(), app_fdb_tables, stateDbFdb, stateMclagDbFdb, m_portsOrch.get());
    }

    virtual void TearDown() override
    {
        delete gSwitchOrch;
        gSwitchOrch = nullptr;
        delete gCrmOrch;
        gCrmOrch = nullptr;
        gDirectory.m_values.clear();
        ut_helper::uninitSaiApi();
    }
};

/* ── helpers ──────────────────────────────────────────────────────────── */

void setUpVlan(PortsOrch *portsOrch)
{
    Port vlan(VLAN40, Port::VLAN);
    vlan.m_vlan_info.vlan_oid = 0x26000000000796;
    vlan.m_vlan_info.vlan_id  = 40;
    vlan.m_members            = set<string>();

    portsOrch->m_portList[VLAN40]           = vlan;
    portsOrch->m_port_ref_count[VLAN40]     = 0;
    portsOrch->saiOidToAlias[0x26000000000796] = VLAN40;
}

void setUpPort(PortsOrch *portsOrch, const string &alias, sai_object_id_t port_oid)
{
    Port port(alias, Port::PHY);
    port.m_index   = 1;
    port.m_port_id = port_oid;

    portsOrch->m_portList[alias]          = port;
    portsOrch->saiOidToAlias[port_oid]    = alias;
}

void setUpVlanMember(PortsOrch *portsOrch, const string &alias, sai_object_id_t bridge_port_oid)
{
    portsOrch->m_portList[alias].m_bridge_port_id  = bridge_port_oid;
    portsOrch->saiOidToAlias[bridge_port_oid]      = alias;
    portsOrch->m_portList[VLAN40].m_members.insert(alias);
}

void triggerUpdate(FdbOrch *fdborch,
                   sai_fdb_event_t type,
                   vector<uint8_t> mac_addr,
                   sai_object_id_t bridge_port_id,
                   sai_object_id_t bv_id)
{
    sai_fdb_entry_t entry;
    for (int i = 0; i < (int)mac_addr.size(); i++)
        entry.mac_address[i] = mac_addr[i];
    entry.bv_id = bv_id;
    fdborch->update(type, &entry, bridge_port_id, SAI_FDB_ENTRY_TYPE_DYNAMIC);
}

/* ── tests ────────────────────────────────────────────────────────────── */

/*
 * TEST 1 — StaleBridgePortOnAgedEventClearsEntry
 *
 * Simulates the exact production incident:
 *   1. A MAC is learned on Ethernet0 (bridge port OID registered in portsOrch).
 *   2. The LAG member is removed: SAI invalidates the bridge port OID silently,
 *      so we erase it from portsOrch's map (mimicking what SAI did below orchagent).
 *   3. An AGED event arrives referencing that now-dead OID.
 *
 * Before fix: orchagent logged an error and returned, leaving the entry in
 *             m_entries → ghost entry → state divergence → traffic blackhole.
 * After fix:  orchagent detects the stale OID, calls clearFdbEntry(), and
 *             removes the entry from m_entries and state DB.
 */
TEST_F(FdbOrchTest, StaleBridgePortOnAgedEventClearsEntry)
{
    setUpVlan(m_portsOrch.get());
    setUpPort(m_portsOrch.get(), ETH0, 0x10000000004a4);
    setUpVlanMember(m_portsOrch.get(), ETH0, 0x3a000000002c33);

    sai_object_id_t bv_id         = m_portsOrch->m_portList[VLAN40].m_vlan_info.vlan_oid;
    sai_object_id_t bridge_port   = m_portsOrch->m_portList[ETH0].m_bridge_port_id;

    /* Step 1: Learn a MAC on Ethernet0 */
    vector<uint8_t> mac = {0x7c, 0xfe, 0x90, 0x12, 0x22, 0xec};
    triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_LEARNED, mac, bridge_port, bv_id);

    ASSERT_EQ(m_fdborch->m_entries.size(), 1u);
    ASSERT_EQ(m_portsOrch->m_portList[ETH0].m_fdb_count, 1);
    ASSERT_EQ(m_portsOrch->m_portList[VLAN40].m_fdb_count, 1);

    string port_val, type_val;
    ASSERT_TRUE(m_fdborch->m_fdbStateTable.hget("Vlan40:7c:fe:90:12:22:ec", "port", port_val));
    ASSERT_EQ(port_val, ETH0);

    /* Step 2: SAI silently invalidates the bridge port OID (LAG member removed) */
    m_portsOrch->m_portList[ETH0].m_bridge_port_id = SAI_NULL_OBJECT_ID;
    m_portsOrch->saiOidToAlias.erase(bridge_port);

    /* Step 3: AGED event arrives with the now-dead bridge port OID */
    triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_AGED, mac, bridge_port, bv_id);

    /* Entry must be gone from internal cache */
    ASSERT_EQ(m_fdborch->m_entries.size(), 0u)
        << "Stale FDB entry was NOT removed from m_entries after AGED event with dead bridge port OID";

    /* State DB must be cleared */
    ASSERT_FALSE(m_fdborch->m_fdbStateTable.hget("Vlan40:7c:fe:90:12:22:ec", "port", port_val))
        << "Stale FDB entry was NOT removed from state DB after AGED event with dead bridge port OID";
}

/*
 * TEST 2 — StaleBridgePortOnMoveEventClearsEntry
 *
 * Same as above but triggered by a MOVE event (MAC moved to a different port
 * while the source bridge port OID is already dead).
 *
 * Before fix: same silent drop and ghost entry.
 * After fix:  stale entry is removed via clearFdbEntry().
 */
TEST_F(FdbOrchTest, StaleBridgePortOnMoveEventClearsEntry)
{
    setUpVlan(m_portsOrch.get());
    setUpPort(m_portsOrch.get(), ETH0, 0x10000000004a4);
    setUpVlanMember(m_portsOrch.get(), ETH0, 0x3a000000002c33);

    sai_object_id_t bv_id       = m_portsOrch->m_portList[VLAN40].m_vlan_info.vlan_oid;
    sai_object_id_t bridge_port = m_portsOrch->m_portList[ETH0].m_bridge_port_id;

    /* Step 1: Learn a MAC on Ethernet0 */
    vector<uint8_t> mac = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
    triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_LEARNED, mac, bridge_port, bv_id);

    ASSERT_EQ(m_fdborch->m_entries.size(), 1u);

    /* Step 2: SAI invalidates the bridge port OID */
    m_portsOrch->m_portList[ETH0].m_bridge_port_id = SAI_NULL_OBJECT_ID;
    m_portsOrch->saiOidToAlias.erase(bridge_port);

    /* Step 3: MOVE event arrives with the dead bridge port OID as source */
    triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_MOVE, mac, bridge_port, bv_id);

    /* Entry must be gone from internal cache */
    ASSERT_EQ(m_fdborch->m_entries.size(), 0u)
        << "Stale FDB entry was NOT removed from m_entries after MOVE event with dead bridge port OID";

    string port_val;
    ASSERT_FALSE(m_fdborch->m_fdbStateTable.hget("Vlan40:aa:bb:cc:dd:ee:ff", "port", port_val))
        << "Stale FDB entry was NOT removed from state DB after MOVE event with dead bridge port OID";
}

/*
 * TEST 3 — LearnEventWithStaleBridgePortIsDropped
 *
 * A LEARN event arrives referencing a bridge port OID that doesn't exist in
 * portsOrch. This is not a stale-entry situation (there is nothing to clean up)
 * so the event should still be dropped, and m_entries stays empty.
 * Verifies the fix did not accidentally change LEARN behaviour.
 */
TEST_F(FdbOrchTest, LearnEventWithStaleBridgePortIsDropped)
{
    setUpVlan(m_portsOrch.get());
    setUpPort(m_portsOrch.get(), ETH0, 0x10000000004a4);

    /* No vlan member set up — bridge port OID is unknown to portsOrch */
    sai_object_id_t unknown_bridge_port = 0x3a000000DEAD00;
    sai_object_id_t bv_id = m_portsOrch->m_portList[VLAN40].m_vlan_info.vlan_oid;

    vector<uint8_t> mac = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
    triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_LEARNED, mac, unknown_bridge_port, bv_id);

    /* Nothing should be added */
    ASSERT_EQ(m_fdborch->m_entries.size(), 0u)
        << "LEARN event with unknown bridge port OID should be dropped";
}

/*
 * TEST 4 — MultipleAgedEventsWithStaleBridgePort
 *
 * Mirrors the 1,046-event burst from the incident. Multiple AGED events arrive
 * with the same dead bridge port OID. The first one removes the entry; the
 * subsequent ones should be silently ignored (no crash, no assertion, no
 * zombie re-insertion).
 */
TEST_F(FdbOrchTest, MultipleAgedEventsWithStaleBridgePort)
{
    setUpVlan(m_portsOrch.get());
    setUpPort(m_portsOrch.get(), ETH0, 0x10000000004a4);
    setUpVlanMember(m_portsOrch.get(), ETH0, 0x3a000000002c33);

    sai_object_id_t bv_id       = m_portsOrch->m_portList[VLAN40].m_vlan_info.vlan_oid;
    sai_object_id_t bridge_port = m_portsOrch->m_portList[ETH0].m_bridge_port_id;

    /* Step 1: Learn a MAC */
    vector<uint8_t> mac = {0xde, 0xad, 0xbe, 0xef, 0x00, 0x01};
    triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_LEARNED, mac, bridge_port, bv_id);
    ASSERT_EQ(m_fdborch->m_entries.size(), 1u);

    /* Step 2: SAI silently invalidates the bridge port OID */
    m_portsOrch->m_portList[ETH0].m_bridge_port_id = SAI_NULL_OBJECT_ID;
    m_portsOrch->saiOidToAlias.erase(bridge_port);

    /* Step 3: Burst of AGED events — simulate the 1,046 drops from the incident */
    for (int i = 0; i < 10; i++)
    {
        triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_AGED, mac, bridge_port, bv_id);
    }

    /* Entry must be gone and system must be stable (no crash, no zombie entry) */
    ASSERT_EQ(m_fdborch->m_entries.size(), 0u)
        << "Stale FDB entry persisted after burst of AGED events with dead bridge port OID";
}

/*
 * TEST 5 — NormalAgedEventStillWorks
 *
 * Sanity check: a normal AGED event where the bridge port OID IS valid must
 * still remove the entry correctly. The fix must not break the happy path.
 */
TEST_F(FdbOrchTest, NormalAgedEventStillWorks)
{
    setUpVlan(m_portsOrch.get());
    setUpPort(m_portsOrch.get(), ETH0, 0x10000000004a4);
    setUpVlanMember(m_portsOrch.get(), ETH0, 0x3a000000002c33);

    sai_object_id_t bv_id       = m_portsOrch->m_portList[VLAN40].m_vlan_info.vlan_oid;
    sai_object_id_t bridge_port = m_portsOrch->m_portList[ETH0].m_bridge_port_id;

    /* Step 1: Learn */
    vector<uint8_t> mac = {0x7c, 0xfe, 0x90, 0x12, 0x22, 0xec};
    triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_LEARNED, mac, bridge_port, bv_id);
    ASSERT_EQ(m_fdborch->m_entries.size(), 1u);

    /* Step 2: Normal AGED event — bridge port OID is still valid */
    triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_AGED, mac, bridge_port, bv_id);

    ASSERT_EQ(m_fdborch->m_entries.size(), 0u)
        << "Normal AGED event did not remove FDB entry";

    string port_val;
    ASSERT_FALSE(m_fdborch->m_fdbStateTable.hget("Vlan40:7c:fe:90:12:22:ec", "port", port_val))
        << "State DB was not cleared after normal AGED event";
}

} // namespace fdb_stale_bridge_port_test
