// SPDX-License-Identifier: GPL-2.0
/*
 * Thunderbolt driver - bus logic (NHI independent)
 *
 * Copyright (c) 2014 Andreas Noever <andreas.noever@gmail.com>
 * Copyright (C) 2019, Intel Corporation
 */

#include <linux/slab.h>
#include <linux/errno.h>
#include <linux/delay.h>
#include <linux/pm_runtime.h>
#include <linux/platform_data/x86/apple.h>

#include "tb.h"
#include "tb_regs.h"
#include "tunnel.h"

#define TB_TIMEOUT		100	/* ms */
#define TB_RELEASE_BW_TIMEOUT	10000	/* ms */

/*
 * How many time bandwidth allocation request from graphics driver is
 * retried if the DP tunnel is still activating.
 */
#define TB_BW_ALLOC_RETRIES	3

/*
 * Minimum bandwidth (in Mb/s) that is needed in the single transmitter/receiver
 * direction. This is 40G - 10% guard band bandwidth.
 */
#define TB_ASYM_MIN		(40000 * 90 / 100)

/*
 * Threshold bandwidth (in Mb/s) that is used to switch the links to
 * asymmetric and back. This is selected as 45G which means when the
 * request is higher than this, we switch the link to asymmetric, and
 * when it is less than this we switch it back. The 45G is selected so
 * that we still have 27G (of the total 72G) for bulk PCIe traffic when
 * switching back to symmetric.
 */
#define TB_ASYM_THRESHOLD	45000

#define MAX_GROUPS		7	/* max Group_ID is 7 */

static unsigned int asym_threshold = TB_ASYM_THRESHOLD;
module_param_named(asym_threshold, asym_threshold, uint, 0444);
MODULE_PARM_DESC(asym_threshold,
		"threshold (Mb/s) when to Gen 4 switch link symmetry. 0 disables. (default: "
		__MODULE_STRING(TB_ASYM_THRESHOLD) ")");

/*
 * Hot events are edge-triggered and can be LOST (2026-07-09 appmana-019<->008:
 * the survivor received neither the unplug nor any later plug for its port;
 * the lane adapter read UNPLUGGED while the stale XDomain stayed registered
 * for 12 hours). Reconciliation periodically compares each root null port's
 * hardware lane state against the software topology and synthesizes the
 * missing hotplug edge, so the CM converges without an event.
 */
#define TB_RECONCILE_INTERVAL_MS	2000

static unsigned int port_reconcile_ms = TB_RECONCILE_INTERVAL_MS;
module_param(port_reconcile_ms, uint, 0644);
MODULE_PARM_DESC(port_reconcile_ms,
		 "interval (ms) for reconciling root port lane state with the software topology, 0 disables (default: "
		 __MODULE_STRING(TB_RECONCILE_INTERVAL_MS) ")");

static bool port_retrain = true;
module_param(port_retrain, bool, 0644);
MODULE_PARM_DESC(port_retrain,
		 "toggle lane disable to re-arm detection on unplugged root ports (default: true)");

/*
 * Plug-directed bounded retrain (tb_port_plug_retrain()). Unlike the blind
 * port_retrain kick this one is allowed under a resident ICM: it only ever
 * touches a port whose lane sample has been STABLE for the whole quiet
 * window (so the firmware's port state machine has settled -- both 05d1e4c
 * wedges were edges inside the firmware's transition window), it is
 * directed by evidence of presence (a lane parked at CONNECTING, or the
 * resident ICM's own connect notification for a latched-off lane), and it
 * is bounded per episode. Kept in lockstep with cm_plug_retrain() in
 * tests/negotiation_model.h.
 */
static bool plug_retrain = true;
module_param(plug_retrain, bool, 0644);
MODULE_PARM_DESC(plug_retrain,
		 "bounded plug-directed lane retrain of stuck root ports (default: true)");

/* Lane sample must be stable this long before a retrain may touch it. */
#define TB_PLUG_RETRAIN_QUIET_MS	10000
/* A resident-ICM connect notification older than this is stale. */
#define TB_PLUG_RETRAIN_HINT_MAX_MS	60000
/* Retrain attempts per episode; episode ends on training or idle reset. */
#define TB_PLUG_RETRAIN_MAX_ATTEMPTS	3
/* An UNPLUGGED port idle this long starts a fresh episode. */
#define TB_PLUG_RETRAIN_IDLE_RESET_MS	30000
/*
 * A resident-ICM notification arriving this soon after our own retrain
 * edge is attributed to that edge (the firmware announces the bounce it
 * just consumed) and must NOT arm a new hint, or every retrain would seed
 * the next one -- a self-sustaining bounce loop (proven in the model:
 * cm_hw_lane_edge arming the hint turns the bounded retrain into a
 * periodic blind one).
 */
#define TB_PLUG_RETRAIN_SELF_MS		5000

/*
 * Full-connector software replug (tb_port_connector_replug_*): both lane
 * adapters disabled TOGETHER, held down, then enabled TOGETHER, then a
 * fresh enumeration. Live 2026-08-23 appmana-001 (ASM246x/KIOXIA
 * enclosure, resident Titan Ridge ICM): the peer arms its secondary-lane
 * receiver only during the connector handshake, so no single-lane edge
 * ever wakes it -- 3/3 bounded lane-directed retrains bounced off, and
 * device-side DPR/SLI/PE pokes were inert -- while both-lanes-down 12 s +
 * both-up + rescan trained the link to bonded x2 20 Gb/s with zero
 * firmware races. The hold must exceed the resident ICM's settling
 * window: the disable is itself an edge the firmware consumes, and
 * re-enabling inside that window is the 2026-08-22 wedge recipe.
 */
#define TB_CONNECTOR_REPLUG_HOLD_MS		12000
/* Replug episodes before the port is left alone (until idle re-arm). */
#define TB_CONNECTOR_REPLUG_MAX_ATTEMPTS	2
/*
 * A stuck secondary idle this long since the last episode re-arms the
 * budget: permanently-degraded hardware gets a slow bounded retry, not a
 * teardown loop.
 */
#define TB_CONNECTOR_REPLUG_IDLE_RESET_MS	600000

#define TB_RECONCILE_PROBE_MS	500

static unsigned int reconcile_probe_ms = TB_RECONCILE_PROBE_MS;
module_param(reconcile_probe_ms, uint, 0644);
MODULE_PARM_DESC(reconcile_probe_ms,
		 "config-space probe timeout (ms) confirming a lane that reads unplugged before its enumerated peer is torn down, 0 trusts the lane state sample alone (default: "
		 __MODULE_STRING(TB_RECONCILE_PROBE_MS) ")");

/**
 * struct tb_cm - Simple Thunderbolt connection manager
 * @tunnel_list: List of active tunnels
 * @dp_resources: List of available DP resources for DP tunneling
 * @hotplug_active: tb_handle_hotplug will stop progressing plug
 *		    events and exit if this is not set (it needs to
 *		    acquire the lock one more time). Used to drain wq
 *		    after cfg has been paused.
 * @remove_work: Work used to remove any unplugged routers after
 *		 runtime resume
 * @reconcile_work: Periodic reconciliation of root port lane state with
 *		    the software topology (synthesizes lost hotplug edges)
 * @icm_hint: A resident ICM (force_sw_cm) emitted a hot-event
 *	      notification of its own (TB_CFG_PKG_ICM_EVENT, the live
 *	      "unexpected event 0xa"). Under a resident ICM the software
 *	      CM receives NO native hot-plug packets -- the firmware eats
 *	      the edges and speaks its own protocol -- so this is the only
 *	      connect-request signal a latched-off port ever produces.
 *	      Consumed (aged) by tb_port_plug_retrain().
 * @icm_hint_at: jiffies @icm_hint was last set.
 * @icm_hint_consumed: A root port enumerated after @icm_hint was armed,
 *		       fulfilling the domain-wide connect notification so
 *		       empty sibling ports do not bounce on it.
 * @last_retrain_at: jiffies of the last plug-directed retrain edge on any
 *		     port; ICM notifications inside the self-attribution
 *		     window after it do not arm @icm_hint.
 * @groups: Bandwidth groups used in this domain.
 */
struct tb_cm {
	struct list_head tunnel_list;
	struct list_head dp_resources;
	bool hotplug_active;
	struct delayed_work remove_work;
	struct delayed_work reconcile_work;
	bool icm_hint;
	bool icm_hint_consumed;
	unsigned long icm_hint_at;
	unsigned long last_retrain_at;
	struct tb_bandwidth_group groups[MAX_GROUPS];
};

static inline struct tb *tcm_to_tb(struct tb_cm *tcm)
{
	return ((void *)tcm - sizeof(struct tb));
}

struct tb_hotplug_event {
	struct delayed_work work;
	struct tb *tb;
	u64 route;
	u8 port;
	bool unplug;
	int retry;
};

static void tb_scan_port(struct tb_port *port);
static void tb_handle_hotplug(struct work_struct *work);
static int tb_dp_resource_unavailable(struct tb *tb, struct tb_port *port,
				      const char *reason);
static void tb_queue_dp_bandwidth_request(struct tb *tb, u64 route, u8 port,
					  int retry, unsigned long delay);
static int __tb_disconnect_xdomain_paths(struct tb *tb, struct tb_xdomain *xd,
					 int transmit_path, int transmit_ring,
					 int receive_path, int receive_ring);

static void tb_queue_hotplug(struct tb *tb, u64 route, u8 port, bool unplug)
{
	struct tb_hotplug_event *ev;

	ev = kmalloc_obj(*ev);
	if (!ev)
		return;

	ev->tb = tb;
	ev->route = route;
	ev->port = port;
	ev->unplug = unplug;
	INIT_DELAYED_WORK(&ev->work, tb_handle_hotplug);
	queue_delayed_work(tb->wq, &ev->work, 0);
}

/* enumeration & hot plug handling */

static void tb_add_dp_resources(struct tb_switch *sw)
{
	struct tb_cm *tcm = tb_priv(sw->tb);
	struct tb_port *port;

	tb_switch_for_each_port(sw, port) {
		if (!tb_port_is_dpin(port))
			continue;

		if (!tb_switch_query_dp_resource(sw, port))
			continue;

		/*
		 * If DP IN on device router exist, position it at the
		 * beginning of the DP resources list, so that it is used
		 * before DP IN of the host router. This way external GPU(s)
		 * will be prioritized when pairing DP IN to a DP OUT.
		 */
		if (tb_route(sw))
			list_add(&port->list, &tcm->dp_resources);
		else
			list_add_tail(&port->list, &tcm->dp_resources);

		tb_port_dbg(port, "DP IN resource available\n");
	}
}

static void tb_remove_dp_resources(struct tb_switch *sw)
{
	struct tb_cm *tcm = tb_priv(sw->tb);
	struct tb_port *port, *tmp;

	/* Clear children resources first */
	tb_switch_for_each_port(sw, port) {
		if (tb_port_has_remote(port))
			tb_remove_dp_resources(port->remote->sw);
	}

	list_for_each_entry_safe(port, tmp, &tcm->dp_resources, list) {
		if (port->sw == sw) {
			tb_port_dbg(port, "DP OUT resource unavailable\n");
			list_del_init(&port->list);
		}
	}
}

static void tb_discover_dp_resource(struct tb *tb, struct tb_port *port)
{
	struct tb_cm *tcm = tb_priv(tb);
	struct tb_port *p;

	list_for_each_entry(p, &tcm->dp_resources, list) {
		if (p == port)
			return;
	}

	tb_port_dbg(port, "DP %s resource available discovered\n",
		    tb_port_is_dpin(port) ? "IN" : "OUT");
	list_add_tail(&port->list, &tcm->dp_resources);
}

static void tb_discover_dp_resources(struct tb *tb)
{
	struct tb_cm *tcm = tb_priv(tb);
	struct tb_tunnel *tunnel;

	list_for_each_entry(tunnel, &tcm->tunnel_list, list) {
		if (!tunnel->cleanup_only && tb_tunnel_is_dp(tunnel))
			tb_discover_dp_resource(tb, tunnel->dst_port);
	}
}

/* Enables CL states up to host router */
static int tb_enable_clx(struct tb_switch *sw)
{
	struct tb_cm *tcm = tb_priv(sw->tb);
	unsigned int clx = TB_CL0S | TB_CL1;
	const struct tb_tunnel *tunnel;
	int ret;

	/*
	 * Currently only enable CLx for the first link. This is enough
	 * to allow the CPU to save energy at least on Intel hardware
	 * and makes it slightly simpler to implement. We may change
	 * this in the future to cover the whole topology if it turns
	 * out to be beneficial.
	 */
	while (sw && tb_switch_depth(sw) > 1)
		sw = tb_switch_parent(sw);

	if (!sw)
		return 0;

	if (tb_switch_depth(sw) != 1)
		return 0;

	/*
	 * If we are re-enabling then check if there is an active DMA
	 * tunnel and in that case bail out.
	 */
	list_for_each_entry(tunnel, &tcm->tunnel_list, list) {
		if (tb_tunnel_is_dma(tunnel)) {
			if (tb_tunnel_port_on_path(tunnel, tb_upstream_port(sw)))
				return 0;
		}
	}

	/*
	 * Initially try with CL2. If that's not supported by the
	 * topology try with CL0s and CL1 and then give up.
	 */
	ret = tb_switch_clx_enable(sw, clx | TB_CL2);
	if (ret == -EOPNOTSUPP)
		ret = tb_switch_clx_enable(sw, clx);
	return ret == -EOPNOTSUPP ? 0 : ret;
}

/*
 * Disables CL states from @sw up to the host router.
 *
 * This can be used to figure out whether the link was setup by us or the
 * boot firmware so we don't accidentally enable them if they were not
 * enabled during discovery.
 */
static bool tb_disable_clx(struct tb_switch *sw)
{
	bool disabled = false;

	do {
		int ret;

		ret = tb_switch_clx_disable(sw);
		if (ret > 0)
			disabled = true;
		else if (ret < 0)
			tb_sw_warn(sw, "failed to disable CL states\n");

		sw = tb_switch_parent(sw);
	} while (sw);

	return disabled;
}

static int tb_increase_switch_tmu_accuracy(struct device *dev, void *data)
{
	struct tb_switch *sw;

	sw = tb_to_switch(dev);
	if (!sw)
		return 0;

	if (tb_switch_tmu_is_configured(sw, TB_SWITCH_TMU_MODE_LOWRES)) {
		enum tb_switch_tmu_mode mode;
		int ret;

		if (tb_switch_clx_is_enabled(sw, TB_CL1))
			mode = TB_SWITCH_TMU_MODE_HIFI_UNI;
		else
			mode = TB_SWITCH_TMU_MODE_HIFI_BI;

		ret = tb_switch_tmu_configure(sw, mode);
		if (ret)
			return ret;

		return tb_switch_tmu_enable(sw);
	}

	return 0;
}

static void tb_increase_tmu_accuracy(struct tb_tunnel *tunnel)
{
	struct tb_switch *sw;

	if (!tunnel)
		return;

	/*
	 * Once first DP tunnel is established we change the TMU
	 * accuracy of first depth child routers (and the host router)
	 * to the highest. This is needed for the DP tunneling to work
	 * but also allows CL0s.
	 *
	 * If both routers are v2 then we don't need to do anything as
	 * they are using enhanced TMU mode that allows all CLx.
	 */
	sw = tunnel->tb->root_switch;
	device_for_each_child(&sw->dev, NULL, tb_increase_switch_tmu_accuracy);
}

static int tb_switch_tmu_hifi_uni_required(struct device *dev, void *not_used)
{
	struct tb_switch *sw = tb_to_switch(dev);

	if (sw && tb_switch_tmu_is_enabled(sw) &&
	    tb_switch_tmu_is_configured(sw, TB_SWITCH_TMU_MODE_HIFI_UNI))
		return 1;

	return device_for_each_child(dev, NULL,
				     tb_switch_tmu_hifi_uni_required);
}

static bool tb_tmu_hifi_uni_required(struct tb *tb)
{
	return device_for_each_child(&tb->dev, NULL,
				     tb_switch_tmu_hifi_uni_required) == 1;
}

static int tb_enable_tmu(struct tb_switch *sw)
{
	int ret;

	/*
	 * If both routers at the end of the link are v2 we simply
	 * enable the enhanced uni-directional mode. That covers all
	 * the CL states. For v1 and before we need to use the normal
	 * rate to allow CL1 (when supported). Otherwise we keep the TMU
	 * running at the highest accuracy.
	 */
	ret = tb_switch_tmu_configure(sw,
			TB_SWITCH_TMU_MODE_MEDRES_ENHANCED_UNI);
	if (ret == -EOPNOTSUPP) {
		if (tb_switch_clx_is_enabled(sw, TB_CL1)) {
			/*
			 * Figure out uni-directional HiFi TMU requirements
			 * currently in the domain. If there are no
			 * uni-directional HiFi requirements we can put the TMU
			 * into LowRes mode.
			 *
			 * Deliberately skip bi-directional HiFi links
			 * as these work independently of other links
			 * (and they do not allow any CL states anyway).
			 */
			if (tb_tmu_hifi_uni_required(sw->tb))
				ret = tb_switch_tmu_configure(sw,
						TB_SWITCH_TMU_MODE_HIFI_UNI);
			else
				ret = tb_switch_tmu_configure(sw,
						TB_SWITCH_TMU_MODE_LOWRES);
		} else {
			ret = tb_switch_tmu_configure(sw, TB_SWITCH_TMU_MODE_HIFI_BI);
		}

		/* If not supported, fallback to bi-directional HiFi */
		if (ret == -EOPNOTSUPP)
			ret = tb_switch_tmu_configure(sw, TB_SWITCH_TMU_MODE_HIFI_BI);
	}
	if (ret)
		return ret;

	/* If it is already enabled in correct mode, don't touch it */
	if (tb_switch_tmu_is_enabled(sw))
		return 0;

	ret = tb_switch_tmu_disable(sw);
	if (ret)
		return ret;

	ret = tb_switch_tmu_post_time(sw);
	if (ret)
		return ret;

	return tb_switch_tmu_enable(sw);
}

static void tb_switch_discover_tunnels(struct tb_switch *sw,
				       struct list_head *list,
				       bool alloc_hopids)
{
	struct tb *tb = sw->tb;
	struct tb_port *port;

	tb_switch_for_each_port(sw, port) {
		struct tb_tunnel *tunnel = NULL;

		switch (port->config.type) {
		case TB_TYPE_DP_HDMI_IN:
			tunnel = tb_tunnel_discover_dp(tb, port, alloc_hopids);
			tb_increase_tmu_accuracy(tunnel);
			break;

		case TB_TYPE_PCIE_DOWN:
			tunnel = tb_tunnel_discover_pci(tb, port, alloc_hopids);
			break;

		case TB_TYPE_USB3_DOWN:
			tunnel = tb_tunnel_discover_usb3(tb, port, alloc_hopids);
			break;

		default:
			break;
		}

		if (tunnel)
			list_add_tail(&tunnel->list, list);
	}

	tb_switch_for_each_port(sw, port) {
		if (tb_port_has_remote(port)) {
			tb_switch_discover_tunnels(port->remote->sw, list,
						   alloc_hopids);
		}
	}
}

static int tb_port_configure_xdomain(struct tb_port *port, struct tb_xdomain *xd)
{
	if (tb_switch_is_usb4(port->sw))
		return usb4_port_configure_xdomain(port, xd);
	return tb_lc_configure_xdomain(port);
}

static void tb_port_unconfigure_xdomain(struct tb_port *port)
{
	if (tb_switch_is_usb4(port->sw))
		usb4_port_unconfigure_xdomain(port);
	else
		tb_lc_unconfigure_xdomain(port);
}

static void tb_scan_xdomain(struct tb_port *port)
{
	struct tb_switch *sw = port->sw;
	struct tb *tb = sw->tb;
	struct tb_xdomain *xd;
	u64 route;

	if (!tb_is_xdomain_enabled())
		return;

	route = tb_downstream_route(port);
	xd = tb_xdomain_find_by_route(tb, route);
	if (xd) {
		tb_xdomain_put(xd);
		return;
	}

	xd = tb_xdomain_alloc(tb, &sw->dev, route, tb->root_switch->uuid,
			      NULL);
	if (xd) {
		tb_port_at(route, sw)->xdomain = xd;
		tb_port_configure_xdomain(port, xd);
		tb_xdomain_add(xd);
	}
}

/*
 * Returns the first inactive port on @sw.
 */
static struct tb_port *tb_find_unused_port(struct tb_switch *sw,
					   enum tb_port_type type)
{
	struct tb_port *port;

	tb_switch_for_each_port(sw, port) {
		if (tb_is_upstream_port(port))
			continue;
		if (port->config.type != type)
			continue;
		if (!port->cap_adap)
			continue;
		if (tb_port_is_enabled(port))
			continue;
		return port;
	}
	return NULL;
}

static struct tb_port *tb_find_usb3_down(struct tb_switch *sw,
					 const struct tb_port *port)
{
	struct tb_port *down;

	down = usb4_switch_map_usb3_down(sw, port);
	if (down && !tb_usb3_port_is_enabled(down))
		return down;
	return NULL;
}

static struct tb_tunnel *tb_find_tunnel(struct tb *tb, enum tb_tunnel_type type,
					struct tb_port *src_port,
					struct tb_port *dst_port)
{
	struct tb_cm *tcm = tb_priv(tb);
	struct tb_tunnel *tunnel;

	list_for_each_entry(tunnel, &tcm->tunnel_list, list) {
		if (tunnel->type == type &&
		    ((src_port && src_port == tunnel->src_port) ||
		     (dst_port && dst_port == tunnel->dst_port))) {
			return tunnel;
		}
	}

	return NULL;
}

static bool tb_tunnels_quarantined(struct tb *tb)
{
	struct tb_cm *tcm = tb_priv(tb);
	const struct tb_tunnel *tunnel;

	list_for_each_entry(tunnel, &tcm->tunnel_list, list) {
		if (tunnel->cleanup_only ||
		    tunnel->state == TB_TUNNEL_TEARDOWN_FAILED)
			return true;
	}

	return false;
}

static struct tb_tunnel *tb_find_first_usb3_tunnel(struct tb *tb,
						   struct tb_port *src_port,
						   struct tb_port *dst_port)
{
	struct tb_port *port, *usb3_down;
	struct tb_switch *sw;

	/* Pick the router that is deepest in the topology */
	if (tb_port_path_direction_downstream(src_port, dst_port))
		sw = dst_port->sw;
	else
		sw = src_port->sw;

	/* Can't be the host router */
	if (sw == tb->root_switch)
		return NULL;

	/* Find the downstream USB4 port that leads to this router */
	port = tb_port_at(tb_route(sw), tb->root_switch);
	/* Find the corresponding host router USB3 downstream port */
	usb3_down = usb4_switch_map_usb3_down(tb->root_switch, port);
	if (!usb3_down)
		return NULL;

	return tb_find_tunnel(tb, TB_TUNNEL_USB3, usb3_down, NULL);
}

/**
 * tb_consumed_usb3_pcie_bandwidth() - Consumed USB3/PCIe bandwidth over a single link
 * @tb: Domain structure
 * @src_port: Source protocol adapter
 * @dst_port: Destination protocol adapter
 * @port: USB4 port the consumed bandwidth is calculated
 * @consumed_up: Consumed upstream bandwidth (Mb/s)
 * @consumed_down: Consumed downstream bandwidth (Mb/s)
 *
 * Calculates consumed USB3 and PCIe bandwidth at @port between path
 * from @src_port to @dst_port. Does not take USB3 tunnel starting from
 * @src_port and ending on @src_port into account because that bandwidth is
 * already included in as part of the "first hop" USB3 tunnel.
 *
 * Return: %0 on success, negative errno otherwise.
 */
static int tb_consumed_usb3_pcie_bandwidth(struct tb *tb,
					   struct tb_port *src_port,
					   struct tb_port *dst_port,
					   struct tb_port *port,
					   int *consumed_up,
					   int *consumed_down)
{
	int pci_consumed_up, pci_consumed_down;
	struct tb_tunnel *tunnel;

	*consumed_up = *consumed_down = 0;

	tunnel = tb_find_first_usb3_tunnel(tb, src_port, dst_port);
	if (tunnel && !tb_port_is_usb3_down(src_port) &&
	    !tb_port_is_usb3_up(dst_port)) {
		int ret;

		ret = tb_tunnel_consumed_bandwidth(tunnel, consumed_up,
						   consumed_down);
		if (ret)
			return ret;
	}

	/*
	 * If there is anything reserved for PCIe bulk traffic take it
	 * into account here too.
	 */
	if (tb_tunnel_reserved_pci(port, &pci_consumed_up, &pci_consumed_down)) {
		*consumed_up += pci_consumed_up;
		*consumed_down += pci_consumed_down;
	}

	return 0;
}

/**
 * tb_consumed_dp_bandwidth() - Consumed DP bandwidth over a single link
 * @tb: Domain structure
 * @src_port: Source protocol adapter
 * @dst_port: Destination protocol adapter
 * @port: USB4 port the consumed bandwidth is calculated
 * @consumed_up: Consumed upstream bandwidth (Mb/s)
 * @consumed_down: Consumed downstream bandwidth (Mb/s)
 *
 * Calculates consumed DP bandwidth at @port between path from @src_port
 * to @dst_port. Does not take tunnel starting from @src_port and ending
 * from @src_port into account.
 *
 * If there is bandwidth reserved for any of the groups between
 * @src_port and @dst_port (but not yet used) that is also taken into
 * account in the returned consumed bandwidth.
 *
 * Return: %0 on success, negative errno otherwise.
 */
static int tb_consumed_dp_bandwidth(struct tb *tb,
				    struct tb_port *src_port,
				    struct tb_port *dst_port,
				    struct tb_port *port,
				    int *consumed_up,
				    int *consumed_down)
{
	int group_reserved[MAX_GROUPS] = {};
	struct tb_cm *tcm = tb_priv(tb);
	struct tb_tunnel *tunnel;
	bool downstream;
	int i, ret;

	*consumed_up = *consumed_down = 0;

	/*
	 * Find all DP tunnels that cross the port and reduce
	 * their consumed bandwidth from the available.
	 */
	list_for_each_entry(tunnel, &tcm->tunnel_list, list) {
		const struct tb_bandwidth_group *group;
		int dp_consumed_up, dp_consumed_down;

		if (tb_tunnel_is_invalid(tunnel))
			continue;

		if (!tb_tunnel_is_dp(tunnel))
			continue;

		if (!tb_tunnel_port_on_path(tunnel, port))
			continue;

		/*
		 * Calculate what is reserved for groups crossing the
		 * same ports only once (as that is reserved for all the
		 * tunnels in the group).
		 */
		group = tunnel->src_port->group;
		if (group && group->reserved && !group_reserved[group->index])
			group_reserved[group->index] = group->reserved;

		/*
		 * Ignore the DP tunnel between src_port and dst_port
		 * because it is the same tunnel and we may be
		 * re-calculating estimated bandwidth.
		 */
		if (tunnel->src_port == src_port &&
		    tunnel->dst_port == dst_port)
			continue;

		ret = tb_tunnel_consumed_bandwidth(tunnel, &dp_consumed_up,
						   &dp_consumed_down);
		if (ret)
			return ret;

		*consumed_up += dp_consumed_up;
		*consumed_down += dp_consumed_down;
	}

	downstream = tb_port_path_direction_downstream(src_port, dst_port);
	for (i = 0; i < ARRAY_SIZE(group_reserved); i++) {
		if (downstream)
			*consumed_down += group_reserved[i];
		else
			*consumed_up += group_reserved[i];
	}

	return 0;
}

static bool tb_asym_supported(struct tb_port *src_port, struct tb_port *dst_port,
			      struct tb_port *port)
{
	bool downstream = tb_port_path_direction_downstream(src_port, dst_port);
	enum tb_link_width width;

	if (tb_is_upstream_port(port))
		width = downstream ? TB_LINK_WIDTH_ASYM_RX : TB_LINK_WIDTH_ASYM_TX;
	else
		width = downstream ? TB_LINK_WIDTH_ASYM_TX : TB_LINK_WIDTH_ASYM_RX;

	return tb_port_width_supported(port, width);
}

/**
 * tb_maximum_bandwidth() - Maximum bandwidth over a single link
 * @tb: Domain structure
 * @src_port: Source protocol adapter
 * @dst_port: Destination protocol adapter
 * @port: USB4 port the total bandwidth is calculated
 * @max_up: Maximum upstream bandwidth (Mb/s)
 * @max_down: Maximum downstream bandwidth (Mb/s)
 * @include_asym: Include bandwidth if the link is switched from
 *		  symmetric to asymmetric
 *
 * Returns maximum possible bandwidth in @max_up and @max_down over a
 * single link at @port. If @include_asym is set then includes the
 * additional banwdith if the links are transitioned into asymmetric to
 * direction from @src_port to @dst_port.
 *
 * Return: %0 on success, negative errno otherwise.
 */
static int tb_maximum_bandwidth(struct tb *tb, struct tb_port *src_port,
				struct tb_port *dst_port, struct tb_port *port,
				int *max_up, int *max_down, bool include_asym)
{
	bool downstream = tb_port_path_direction_downstream(src_port, dst_port);
	int link_speed, link_width, up_bw, down_bw;

	/*
	 * Can include asymmetric, only if it is actually supported by
	 * the lane adapter.
	 */
	if (!tb_asym_supported(src_port, dst_port, port))
		include_asym = false;

	if (tb_is_upstream_port(port)) {
		link_speed = port->sw->link_speed;
		/*
		 * sw->link_width is from upstream perspective so we use
		 * the opposite for downstream of the host router.
		 */
		if (port->sw->link_width == TB_LINK_WIDTH_ASYM_TX) {
			up_bw = link_speed * 3 * 1000;
			down_bw = link_speed * 1 * 1000;
		} else if (port->sw->link_width == TB_LINK_WIDTH_ASYM_RX) {
			up_bw = link_speed * 1 * 1000;
			down_bw = link_speed * 3 * 1000;
		} else if (include_asym) {
			/*
			 * The link is symmetric at the moment but we
			 * can switch it to asymmetric as needed. Report
			 * this bandwidth as available (even though it
			 * is not yet enabled).
			 */
			if (downstream) {
				up_bw = link_speed * 1 * 1000;
				down_bw = link_speed * 3 * 1000;
			} else {
				up_bw = link_speed * 3 * 1000;
				down_bw = link_speed * 1 * 1000;
			}
		} else {
			up_bw = link_speed * port->sw->link_width * 1000;
			down_bw = up_bw;
		}
	} else {
		link_speed = tb_port_get_link_speed(port);
		if (link_speed < 0)
			return link_speed;

		link_width = tb_port_get_link_width(port);
		if (link_width < 0)
			return link_width;

		if (link_width == TB_LINK_WIDTH_ASYM_TX) {
			up_bw = link_speed * 1 * 1000;
			down_bw = link_speed * 3 * 1000;
		} else if (link_width == TB_LINK_WIDTH_ASYM_RX) {
			up_bw = link_speed * 3 * 1000;
			down_bw = link_speed * 1 * 1000;
		} else if (include_asym) {
			/*
			 * The link is symmetric at the moment but we
			 * can switch it to asymmetric as needed. Report
			 * this bandwidth as available (even though it
			 * is not yet enabled).
			 */
			if (downstream) {
				up_bw = link_speed * 1 * 1000;
				down_bw = link_speed * 3 * 1000;
			} else {
				up_bw = link_speed * 3 * 1000;
				down_bw = link_speed * 1 * 1000;
			}
		} else {
			up_bw = link_speed * link_width * 1000;
			down_bw = up_bw;
		}
	}

	/* Leave 10% guard band */
	*max_up = up_bw - up_bw / 10;
	*max_down = down_bw - down_bw / 10;

	tb_port_dbg(port, "link maximum bandwidth %d/%d Mb/s\n", *max_up, *max_down);
	return 0;
}

/**
 * tb_available_bandwidth() - Available bandwidth for tunneling
 * @tb: Domain structure
 * @src_port: Source protocol adapter
 * @dst_port: Destination protocol adapter
 * @available_up: Available bandwidth upstream (Mb/s)
 * @available_down: Available bandwidth downstream (Mb/s)
 * @include_asym: Include bandwidth if the link is switched from
 *		  symmetric to asymmetric
 *
 * Calculates maximum available bandwidth for protocol tunneling between
 * @src_port and @dst_port at the moment. This is minimum of maximum
 * link bandwidth across all links reduced by currently consumed
 * bandwidth on that link.
 *
 * If @include_asym is true then includes also bandwidth that can be
 * added when the links are transitioned into asymmetric (but does not
 * transition the links).
 *
 * Return: %0 on success, negative errno otherwise.
 */
static int tb_available_bandwidth(struct tb *tb, struct tb_port *src_port,
				 struct tb_port *dst_port, int *available_up,
				 int *available_down, bool include_asym)
{
	struct tb_port *port;
	int ret;

	/* Maximum possible bandwidth asymmetric Gen 4 link is 120 Gb/s */
	*available_up = *available_down = 120000;

	/* Find the minimum available bandwidth over all links */
	tb_for_each_port_on_path(src_port, dst_port, port) {
		int max_up, max_down, consumed_up, consumed_down;

		if (!tb_port_is_null(port))
			continue;

		ret = tb_maximum_bandwidth(tb, src_port, dst_port, port,
					   &max_up, &max_down, include_asym);
		if (ret)
			return ret;

		ret = tb_consumed_usb3_pcie_bandwidth(tb, src_port, dst_port,
						      port, &consumed_up,
						      &consumed_down);
		if (ret)
			return ret;
		max_up -= consumed_up;
		max_down -= consumed_down;

		ret = tb_consumed_dp_bandwidth(tb, src_port, dst_port, port,
					       &consumed_up, &consumed_down);
		if (ret)
			return ret;
		max_up -= consumed_up;
		max_down -= consumed_down;

		if (max_up < *available_up)
			*available_up = max_up;
		if (max_down < *available_down)
			*available_down = max_down;
	}

	if (*available_up < 0)
		*available_up = 0;
	if (*available_down < 0)
		*available_down = 0;

	return 0;
}

static int tb_release_unused_usb3_bandwidth(struct tb *tb,
					    struct tb_port *src_port,
					    struct tb_port *dst_port)
{
	struct tb_tunnel *tunnel;

	tunnel = tb_find_first_usb3_tunnel(tb, src_port, dst_port);
	return tunnel ? tb_tunnel_release_unused_bandwidth(tunnel) : 0;
}

static void tb_reclaim_usb3_bandwidth(struct tb *tb, struct tb_port *src_port,
				      struct tb_port *dst_port)
{
	int ret, available_up, available_down;
	struct tb_tunnel *tunnel;

	tunnel = tb_find_first_usb3_tunnel(tb, src_port, dst_port);
	if (!tunnel)
		return;

	tb_tunnel_dbg(tunnel, "reclaiming unused bandwidth\n");

	/*
	 * Calculate available bandwidth for the first hop USB3 tunnel.
	 * That determines the whole USB3 bandwidth for this branch.
	 */
	ret = tb_available_bandwidth(tb, tunnel->src_port, tunnel->dst_port,
				     &available_up, &available_down, false);
	if (ret) {
		tb_tunnel_warn(tunnel, "failed to calculate available bandwidth\n");
		return;
	}

	tb_tunnel_dbg(tunnel, "available bandwidth %d/%d Mb/s\n", available_up,
		      available_down);

	tb_tunnel_reclaim_available_bandwidth(tunnel, &available_up, &available_down);
}

static int tb_tunnel_usb3(struct tb *tb, struct tb_switch *sw)
{
	struct tb_switch *parent = tb_switch_parent(sw);
	int ret, available_up, available_down;
	struct tb_port *up, *down, *port;
	struct tb_cm *tcm = tb_priv(tb);
	struct tb_tunnel *tunnel;

	if (tb_tunnels_quarantined(tb))
		return -EUCLEAN;

	if (!tb_acpi_may_tunnel_usb3()) {
		tb_dbg(tb, "USB3 tunneling disabled, not creating tunnel\n");
		return 0;
	}

	up = tb_switch_find_port(sw, TB_TYPE_USB3_UP);
	if (!up)
		return 0;

	if (!sw->link_usb4)
		return 0;

	/*
	 * Look up available down port. Since we are chaining it should
	 * be found right above this switch.
	 */
	port = tb_switch_downstream_port(sw);
	down = tb_find_usb3_down(parent, port);
	if (!down)
		return 0;

	if (tb_route(parent)) {
		struct tb_port *parent_up;
		/*
		 * Check first that the parent switch has its upstream USB3
		 * port enabled. Otherwise the chain is not complete and
		 * there is no point setting up a new tunnel.
		 */
		parent_up = tb_switch_find_port(parent, TB_TYPE_USB3_UP);
		if (!parent_up || !tb_port_is_enabled(parent_up))
			return 0;

		/* Make all unused bandwidth available for the new tunnel */
		ret = tb_release_unused_usb3_bandwidth(tb, down, up);
		if (ret)
			return ret;
	}

	ret = tb_available_bandwidth(tb, down, up, &available_up, &available_down,
				     false);
	if (ret)
		goto err_reclaim;

	tb_port_dbg(up, "available bandwidth for new USB3 tunnel %d/%d Mb/s\n",
		    available_up, available_down);

	/*
	 * If the available bandwidth is less than 1.5 Gb/s notify
	 * userspace that the connected isochronous device may not work
	 * properly.
	 */
	if (available_up < 1500 || available_down < 1500)
		tb_tunnel_event(tb, TB_TUNNEL_LOW_BANDWIDTH, TB_TUNNEL_USB3,
				down, up);

	tunnel = tb_tunnel_alloc_usb3(tb, up, down, available_up,
				      available_down);
	if (!tunnel) {
		ret = -ENOMEM;
		goto err_reclaim;
	}

	ret = tb_tunnel_activate(tunnel);
	if (ret) {
		tb_port_info(up,
			     "USB3 tunnel activation failed, aborting\n");
		if (ret == -EUCLEAN) {
			list_add_tail(&tunnel->list, &tcm->tunnel_list);
			mod_delayed_work(tb->wq, &tcm->remove_work,
					 msecs_to_jiffies(1000));
			return ret;
		}
		goto err_free;
	}

	list_add_tail(&tunnel->list, &tcm->tunnel_list);
	if (tb_route(parent))
		tb_reclaim_usb3_bandwidth(tb, down, up);

	return 0;

err_free:
	tb_tunnel_put(tunnel);
err_reclaim:
	if (tb_route(parent))
		tb_reclaim_usb3_bandwidth(tb, down, up);

	return ret;
}

static int tb_create_usb3_tunnels(struct tb_switch *sw)
{
	struct tb_port *port;
	int ret;

	if (!tb_acpi_may_tunnel_usb3())
		return 0;

	if (tb_route(sw)) {
		ret = tb_tunnel_usb3(sw->tb, sw);
		if (ret)
			return ret;
	}

	tb_switch_for_each_port(sw, port) {
		if (!tb_port_has_remote(port))
			continue;
		ret = tb_create_usb3_tunnels(port->remote->sw);
		if (ret)
			return ret;
	}

	return 0;
}

/**
 * tb_configure_asym() - Transition links to asymmetric if needed
 * @tb: Domain structure
 * @src_port: Source adapter to start the transition
 * @dst_port: Destination adapter
 * @requested_up: Additional bandwidth (Mb/s) required upstream
 * @requested_down: Additional bandwidth (Mb/s) required downstream
 *
 * Transition links between @src_port and @dst_port into asymmetric, with
 * three lanes in the direction from @src_port towards @dst_port and one lane
 * in the opposite direction, if the bandwidth requirements
 * (requested + currently consumed) on that link exceed @asym_threshold.
 *
 * Must be called with available >= requested over all links.
 *
 * Return: %0 on success, negative errno otherwise.
 */
static int tb_configure_asym(struct tb *tb, struct tb_port *src_port,
			     struct tb_port *dst_port, int requested_up,
			     int requested_down)
{
	bool clx = false, clx_disabled = false, downstream;
	struct tb_switch *sw;
	struct tb_port *up;
	int ret = 0;

	if (!asym_threshold)
		return 0;

	downstream = tb_port_path_direction_downstream(src_port, dst_port);
	/* Pick up router deepest in the hierarchy */
	if (downstream)
		sw = dst_port->sw;
	else
		sw = src_port->sw;

	tb_for_each_upstream_port_on_path(src_port, dst_port, up) {
		struct tb_port *down = tb_switch_downstream_port(up->sw);
		enum tb_link_width width_up, width_down;
		int consumed_up, consumed_down;

		ret = tb_consumed_dp_bandwidth(tb, src_port, dst_port, up,
					       &consumed_up, &consumed_down);
		if (ret)
			break;

		if (downstream) {
			/*
			 * Downstream so make sure upstream is within the 36G
			 * (40G - guard band 10%), and the requested is above
			 * what the threshold is.
			 */
			if (consumed_up + requested_up >= TB_ASYM_MIN) {
				ret = -ENOBUFS;
				break;
			}
			/* Does consumed + requested exceed the threshold */
			if (consumed_down + requested_down < asym_threshold)
				continue;

			width_up = TB_LINK_WIDTH_ASYM_RX;
			width_down = TB_LINK_WIDTH_ASYM_TX;
		} else {
			/* Upstream, the opposite of above */
			if (consumed_down + requested_down >= TB_ASYM_MIN) {
				ret = -ENOBUFS;
				break;
			}
			if (consumed_up + requested_up < asym_threshold)
				continue;

			width_up = TB_LINK_WIDTH_ASYM_TX;
			width_down = TB_LINK_WIDTH_ASYM_RX;
		}

		if (up->sw->link_width == width_up)
			continue;

		if (!tb_port_width_supported(up, width_up) ||
		    !tb_port_width_supported(down, width_down))
			continue;

		/*
		 * Disable CL states before doing any transitions. We
		 * delayed it until now that we know there is a real
		 * transition taking place.
		 */
		if (!clx_disabled) {
			clx = tb_disable_clx(sw);
			clx_disabled = true;
		}

		tb_sw_dbg(up->sw, "configuring asymmetric link\n");

		/*
		 * Here requested + consumed > threshold so we need to
		 * transition the link into asymmetric now.
		 */
		ret = tb_switch_set_link_width(up->sw, width_up);
		if (ret) {
			tb_sw_warn(up->sw, "failed to set link width\n");
			break;
		}
	}

	/* Re-enable CL states if they were previosly enabled */
	if (clx)
		tb_enable_clx(sw);

	return ret;
}

/**
 * tb_configure_sym() - Transition links to symmetric if possible
 * @tb: Domain structure
 * @src_port: Source adapter to start the transition
 * @dst_port: Destination adapter
 * @keep_asym: Keep asymmetric link if preferred
 *
 * Goes over each link from @src_port to @dst_port and tries to
 * transition the link to symmetric if the currently consumed bandwidth
 * allows and link asymmetric preference is ignored (if @keep_asym is %false).
 *
 * Return: %0 on success, negative errno otherwise.
 */
static int tb_configure_sym(struct tb *tb, struct tb_port *src_port,
			    struct tb_port *dst_port, bool keep_asym)
{
	bool clx = false, clx_disabled = false, downstream;
	struct tb_switch *sw;
	struct tb_port *up;
	int ret = 0;

	if (!asym_threshold)
		return 0;

	downstream = tb_port_path_direction_downstream(src_port, dst_port);
	/* Pick up router deepest in the hierarchy */
	if (downstream)
		sw = dst_port->sw;
	else
		sw = src_port->sw;

	tb_for_each_upstream_port_on_path(src_port, dst_port, up) {
		int consumed_up, consumed_down;

		/* Already symmetric */
		if (up->sw->link_width <= TB_LINK_WIDTH_DUAL)
			continue;
		/* Unplugged, no need to switch */
		if (up->sw->is_unplugged)
			continue;

		ret = tb_consumed_dp_bandwidth(tb, src_port, dst_port, up,
					       &consumed_up, &consumed_down);
		if (ret)
			break;

		if (downstream) {
			/*
			 * Downstream so we want the consumed_down < threshold.
			 * Upstream traffic should be less than 36G (40G
			 * guard band 10%) as the link was configured asymmetric
			 * already.
			 */
			if (consumed_down >= asym_threshold)
				continue;
		} else {
			if (consumed_up >= asym_threshold)
				continue;
		}

		if (up->sw->link_width == TB_LINK_WIDTH_DUAL)
			continue;

		/*
		 * Here consumed < threshold so we can transition the
		 * link to symmetric.
		 *
		 * However, if the router prefers asymmetric link we
		 * honor that (unless @keep_asym is %false).
		 */
		if (keep_asym &&
		    up->sw->preferred_link_width > TB_LINK_WIDTH_DUAL) {
			tb_sw_dbg(up->sw, "keeping preferred asymmetric link\n");
			continue;
		}

		/* Disable CL states before doing any transitions */
		if (!clx_disabled) {
			clx = tb_disable_clx(sw);
			clx_disabled = true;
		}

		tb_sw_dbg(up->sw, "configuring symmetric link\n");

		ret = tb_switch_set_link_width(up->sw, TB_LINK_WIDTH_DUAL);
		if (ret) {
			tb_sw_warn(up->sw, "failed to set link width\n");
			break;
		}
	}

	/* Re-enable CL states if they were previosly enabled */
	if (clx)
		tb_enable_clx(sw);

	return ret;
}

static void tb_configure_link(struct tb_port *down, struct tb_port *up,
			      struct tb_switch *sw)
{
	struct tb *tb = sw->tb;

	/* Link the routers using both links if available */
	down->remote = up;
	up->remote = down;
	if (down->dual_link_port && up->dual_link_port) {
		down->dual_link_port->remote = up->dual_link_port;
		up->dual_link_port->remote = down->dual_link_port;
	}

	/*
	 * Enable lane bonding if the link is currently two single lane
	 * links.
	 */
	if (sw->link_width < TB_LINK_WIDTH_DUAL)
		tb_switch_set_link_width(sw, TB_LINK_WIDTH_DUAL);

	/*
	 * Device router that comes up as symmetric link is
	 * connected deeper in the hierarchy, we transition the links
	 * above into symmetric if bandwidth allows.
	 */
	if (tb_switch_depth(sw) > 1 &&
	    tb_port_get_link_generation(up) >= 4 &&
	    up->sw->link_width == TB_LINK_WIDTH_DUAL) {
		struct tb_port *host_port;

		host_port = tb_port_at(tb_route(sw), tb->root_switch);
		tb_configure_sym(tb, host_port, up, false);
	}

	/* Set the link configured */
	tb_switch_configure_link(sw);
}

/*
 * tb_scan_switch() - scan for and initialize downstream switches
 */
static void tb_scan_switch(struct tb_switch *sw)
{
	struct tb_port *port;

	pm_runtime_get_sync(&sw->dev);

	tb_switch_for_each_port(sw, port)
		tb_scan_port(port);

	pm_runtime_mark_last_busy(&sw->dev);
	pm_runtime_put_autosuspend(&sw->dev);
}

/*
 * tb_scan_port() - check for and initialize switches below port
 */
static void tb_scan_port(struct tb_port *port)
{
	struct tb_cm *tcm = tb_priv(port->sw->tb);
	struct tb_port *upstream_port;
	bool discovery = false;
	struct tb_switch *sw;

	if (tb_is_upstream_port(port))
		return;

	if (tb_port_is_dpout(port) && tb_dp_port_hpd_is_active(port) == 1 &&
	    !tb_dp_port_is_enabled(port)) {
		tb_port_dbg(port, "DP adapter HPD set, queuing hotplug\n");
		tb_queue_hotplug(port->sw->tb, tb_route(port->sw), port->port,
				 false);
		return;
	}

	if (port->config.type != TB_TYPE_PORT)
		return;
	if (port->dual_link_port && port->link_nr)
		return; /*
			 * Downstream switch is reachable through two ports.
			 * Only scan on the primary port (link_nr == 0).
			 */

	if (port->usb4)
		pm_runtime_get_sync(&port->usb4->dev);

	if (tb_wait_for_port(port, false) <= 0)
		goto out_rpm_put;
	if (port->remote) {
		tb_port_dbg(port, "port already has a remote\n");
		goto out_rpm_put;
	}

	sw = tb_switch_alloc(port->sw->tb, &port->sw->dev,
			     tb_downstream_route(port));
	if (IS_ERR(sw)) {
		/*
		 * Make the downstream retimers available even if there
		 * is no router connected.
		 */
		tb_retimer_scan(port, true);

		/*
		 * If there is an error accessing the connected switch
		 * it may be connected to another domain. Also we allow
		 * the other domain to be connected to a max depth switch.
		 */
		if (PTR_ERR(sw) == -EIO || PTR_ERR(sw) == -EADDRNOTAVAIL)
			tb_scan_xdomain(port);
		goto out_rpm_put;
	}

	if (tb_switch_configure(sw)) {
		tb_switch_put(sw);
		goto out_rpm_put;
	}

	/*
	 * If there was previously another domain connected remove it
	 * first. Mark it unplugged so the unregister funnel
	 * (tb_domain_unregister_unplugged_xdomains(), run after tb->lock
	 * is dropped) removes the device from the bus; tb_xdomain_remove()
	 * alone no longer does.
	 */
	if (port->xdomain) {
		port->xdomain->path_teardown_err =
			__tb_disconnect_xdomain_paths(port->sw->tb,
						      port->xdomain, -1, -1, -1, -1);
		/*
		 * Loud, because this is a REPLACEMENT, not a hotplug: a scan
		 * found a router where an XDomain already existed. Every pass
		 * through here destroys the peer object and everything built
		 * on it -- tbframe sees TBFRAME_DOWN_UNPLUG, tears the session
		 * down and republishes a fresh usb4_rdmaN. If the reconcile is
		 * synthesizing plugs on a port that is already enumerated,
		 * this becomes a churn loop that no session can outlive.
		 */
		tb_port_warn(port,
			     "replacing existing XDomain %llx on scan (route %llx)\n",
			     port->xdomain->route, tb_route(sw));
		port->xdomain->is_unplugged = true;
		tb_xdomain_remove(port->xdomain);
		tb_port_unconfigure_xdomain(port);
		port->xdomain = NULL;
	}

	/*
	 * Do not send uevents until we have discovered all existing
	 * tunnels and know which switches were authorized already by
	 * the boot firmware.
	 */
	if (!tcm->hotplug_active) {
		dev_set_uevent_suppress(&sw->dev, true);
		discovery = true;
	}

	/*
	 * At the moment Thunderbolt 2 and beyond (devices with LC) we
	 * can support runtime PM.
	 */
	sw->rpm = sw->generation > 1;

	if (tb_switch_add(sw)) {
		tb_switch_put(sw);
		goto out_rpm_put;
	}

	upstream_port = tb_upstream_port(sw);
	tb_configure_link(port, upstream_port, sw);

	/*
	 * Scan for downstream retimers. We only scan them after the
	 * router has been enumerated to avoid issues with certain
	 * Pluggable devices that expect the host to enumerate them
	 * within certain timeout.
	 */
	tb_retimer_scan(port, true);

	/*
	 * CL0s and CL1 are enabled and supported together.
	 * Silently ignore CLx enabling in case CLx is not supported.
	 */
	if (discovery)
		tb_sw_dbg(sw, "discovery, not touching CL states\n");
	else if (tb_enable_clx(sw))
		tb_sw_warn(sw, "failed to enable CL states\n");

	if (tb_enable_tmu(sw))
		tb_sw_warn(sw, "failed to enable TMU\n");

	/*
	 * Configuration valid needs to be set after the TMU has been
	 * enabled for the upstream port of the router so we do it here.
	 */
	tb_switch_configuration_valid(sw);

	/* Scan upstream retimers */
	tb_retimer_scan(upstream_port, true);

	/*
	 * Create USB 3.x tunnels only when the switch is plugged to the
	 * domain. This is because we scan the domain also during discovery
	 * and want to discover existing USB 3.x tunnels before we create
	 * any new.
	 */
	if (tcm->hotplug_active && tb_tunnel_usb3(sw->tb, sw))
		tb_sw_warn(sw, "USB3 tunnel creation failed\n");

	tb_add_dp_resources(sw);
	tb_scan_switch(sw);

out_rpm_put:
	if (port->usb4) {
		pm_runtime_mark_last_busy(&port->usb4->dev);
		pm_runtime_put_autosuspend(&port->usb4->dev);
	}
}

static void
tb_recalc_estimated_bandwidth_for_group(struct tb_bandwidth_group *group)
{
	struct tb_tunnel *first_tunnel;
	struct tb *tb = group->tb;
	struct tb_port *in;
	int ret;

	tb_dbg(tb, "re-calculating bandwidth estimation for group %u\n",
	       group->index);

	first_tunnel = NULL;
	list_for_each_entry(in, &group->ports, group_list) {
		int estimated_bw, estimated_up, estimated_down;
		struct tb_tunnel *tunnel;
		struct tb_port *out;

		if (!usb4_dp_port_bandwidth_mode_enabled(in))
			continue;

		tunnel = tb_find_tunnel(tb, TB_TUNNEL_DP, in, NULL);
		if (WARN_ON(!tunnel))
			break;

		if (!first_tunnel) {
			/*
			 * Since USB3 bandwidth is shared by all DP
			 * tunnels under the host router USB4 port, even
			 * if they do not begin from the host router, we
			 * can release USB3 bandwidth just once and not
			 * for each tunnel separately.
			 */
			first_tunnel = tunnel;
			ret = tb_release_unused_usb3_bandwidth(tb,
				first_tunnel->src_port, first_tunnel->dst_port);
			if (ret) {
				tb_tunnel_warn(tunnel,
					"failed to release unused bandwidth\n");
				break;
			}
		}

		out = tunnel->dst_port;
		ret = tb_available_bandwidth(tb, in, out, &estimated_up,
					     &estimated_down, true);
		if (ret) {
			tb_tunnel_warn(tunnel,
				"failed to re-calculate estimated bandwidth\n");
			break;
		}

		/*
		 * Estimated bandwidth includes:
		 *  - already allocated bandwidth for the DP tunnel
		 *  - available bandwidth along the path
		 *  - bandwidth allocated for USB 3.x but not used.
		 */
		if (tb_tunnel_direction_downstream(tunnel))
			estimated_bw = estimated_down;
		else
			estimated_bw = estimated_up;

		/*
		 * If there is reserved bandwidth for the group that is
		 * not yet released we report that too.
		 */
		tb_tunnel_dbg(tunnel,
			      "re-calculated estimated bandwidth %u (+ %u reserved) = %u Mb/s\n",
			      estimated_bw, group->reserved,
			      estimated_bw + group->reserved);

		if (usb4_dp_port_set_estimated_bandwidth(in,
				estimated_bw + group->reserved))
			tb_tunnel_warn(tunnel,
				       "failed to update estimated bandwidth\n");
	}

	if (first_tunnel)
		tb_reclaim_usb3_bandwidth(tb, first_tunnel->src_port,
					  first_tunnel->dst_port);

	tb_dbg(tb, "bandwidth estimation for group %u done\n", group->index);
}

static void tb_recalc_estimated_bandwidth(struct tb *tb)
{
	struct tb_cm *tcm = tb_priv(tb);
	int i;

	tb_dbg(tb, "bandwidth consumption changed, re-calculating estimated bandwidth\n");

	for (i = 0; i < ARRAY_SIZE(tcm->groups); i++) {
		struct tb_bandwidth_group *group = &tcm->groups[i];

		if (!list_empty(&group->ports))
			tb_recalc_estimated_bandwidth_for_group(group);
	}

	tb_dbg(tb, "bandwidth re-calculation done\n");
}

static bool __release_group_bandwidth(struct tb_bandwidth_group *group)
{
	if (group->reserved) {
		tb_dbg(group->tb, "group %d released total %d Mb/s\n", group->index,
			group->reserved);
		group->reserved = 0;
		return true;
	}
	return false;
}

static void __configure_group_sym(struct tb_bandwidth_group *group)
{
	struct tb_tunnel *tunnel;
	struct tb_port *in;

	if (list_empty(&group->ports))
		return;

	/*
	 * All the tunnels in the group go through the same USB4 links
	 * so we find the first one here and pass the IN and OUT
	 * adapters to tb_configure_sym() which now transitions the
	 * links back to symmetric if bandwidth requirement < asym_threshold.
	 *
	 * We do this here to avoid unnecessary transitions (for example
	 * if the graphics released bandwidth for other tunnel in the
	 * same group).
	 */
	in = list_first_entry(&group->ports, struct tb_port, group_list);
	tunnel = tb_find_tunnel(group->tb, TB_TUNNEL_DP, in, NULL);
	if (tunnel)
		tb_configure_sym(group->tb, in, tunnel->dst_port, true);
}

static void tb_bandwidth_group_release_work(struct work_struct *work)
{
	struct tb_bandwidth_group *group =
		container_of(work, typeof(*group), release_work.work);
	struct tb *tb = group->tb;

	mutex_lock(&tb->lock);
	if (__release_group_bandwidth(group))
		tb_recalc_estimated_bandwidth(tb);
	__configure_group_sym(group);
	mutex_unlock(&tb->lock);
}

static void tb_init_bandwidth_groups(struct tb_cm *tcm)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(tcm->groups); i++) {
		struct tb_bandwidth_group *group = &tcm->groups[i];

		group->tb = tcm_to_tb(tcm);
		group->index = i + 1;
		INIT_LIST_HEAD(&group->ports);
		INIT_DELAYED_WORK(&group->release_work,
				  tb_bandwidth_group_release_work);
	}
}

static void tb_bandwidth_group_attach_port(struct tb_bandwidth_group *group,
					   struct tb_port *in)
{
	if (!group || WARN_ON(in->group))
		return;

	in->group = group;
	list_add_tail(&in->group_list, &group->ports);

	tb_port_dbg(in, "attached to bandwidth group %d\n", group->index);
}

static struct tb_bandwidth_group *tb_find_free_bandwidth_group(struct tb_cm *tcm)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(tcm->groups); i++) {
		struct tb_bandwidth_group *group = &tcm->groups[i];

		if (list_empty(&group->ports))
			return group;
	}

	return NULL;
}

static struct tb_bandwidth_group *
tb_attach_bandwidth_group(struct tb_cm *tcm, struct tb_port *in,
			  struct tb_port *out)
{
	struct tb_bandwidth_group *group;
	struct tb_tunnel *tunnel;

	/*
	 * Find all DP tunnels that go through all the same USB4 links
	 * as this one. Because we always setup tunnels the same way we
	 * can just check for the routers at both ends of the tunnels
	 * and if they are the same we have a match.
	 */
	list_for_each_entry(tunnel, &tcm->tunnel_list, list) {
		if (!tb_tunnel_is_dp(tunnel))
			continue;

		if (tunnel->src_port->sw == in->sw &&
		    tunnel->dst_port->sw == out->sw) {
			group = tunnel->src_port->group;
			if (group) {
				tb_bandwidth_group_attach_port(group, in);
				return group;
			}
		}
	}

	/* Pick up next available group then */
	group = tb_find_free_bandwidth_group(tcm);
	if (group)
		tb_bandwidth_group_attach_port(group, in);
	else
		tb_port_warn(in, "no available bandwidth groups\n");

	return group;
}

static void tb_discover_bandwidth_group(struct tb_cm *tcm, struct tb_port *in,
					struct tb_port *out)
{
	if (usb4_dp_port_bandwidth_mode_enabled(in)) {
		int index, i;

		index = usb4_dp_port_group_id(in);
		for (i = 0; i < ARRAY_SIZE(tcm->groups); i++) {
			if (tcm->groups[i].index == index) {
				tb_bandwidth_group_attach_port(&tcm->groups[i], in);
				return;
			}
		}
	}

	tb_attach_bandwidth_group(tcm, in, out);
}

static void tb_detach_bandwidth_group(struct tb_port *in)
{
	struct tb_bandwidth_group *group = in->group;

	if (group) {
		in->group = NULL;
		list_del_init(&in->group_list);

		tb_port_dbg(in, "detached from bandwidth group %d\n", group->index);

		/* No more tunnels so release the reserved bandwidth if any */
		if (list_empty(&group->ports)) {
			cancel_delayed_work(&group->release_work);
			__release_group_bandwidth(group);
		}
	}
}

static void tb_discover_tunnels(struct tb *tb)
{
	struct tb_cm *tcm = tb_priv(tb);
	struct tb_tunnel *tunnel;

	tb_switch_discover_tunnels(tb->root_switch, &tcm->tunnel_list, true);

	list_for_each_entry(tunnel, &tcm->tunnel_list, list) {
		if (tunnel->cleanup_only)
			continue;
		if (tb_tunnel_is_pci(tunnel)) {
			struct tb_switch *parent = tunnel->dst_port->sw;

			while (parent != tunnel->src_port->sw) {
				parent->boot = true;
				parent = tb_switch_parent(parent);
			}
		} else if (tb_tunnel_is_dp(tunnel)) {
			struct tb_port *in = tunnel->src_port;
			struct tb_port *out = tunnel->dst_port;

			/* Keep the domain from powering down */
			pm_runtime_get_sync(&in->sw->dev);
			pm_runtime_get_sync(&out->sw->dev);

			tb_discover_bandwidth_group(tcm, in, out);
		}
	}
}

static int tb_deactivate_and_free_tunnel(struct tb_tunnel *tunnel)
{
	struct tb_port *src_port, *dst_port;
	struct tb *tb;
	int ret;

	if (!tunnel)
		return 0;

	ret = tb_tunnel_deactivate(tunnel);
	if (ret)
		return ret;

	list_del_init(&tunnel->list);

	if (tunnel->cleanup_only) {
		WARN_ON(tb_tunnel_put(tunnel));
		return 0;
	}

	tb = tunnel->tb;
	src_port = tunnel->src_port;
	dst_port = tunnel->dst_port;

	switch (tunnel->type) {
	case TB_TUNNEL_DP:
		tb_detach_bandwidth_group(src_port);
		/*
		 * In case of DP tunnel make sure the DP IN resource is
		 * deallocated properly.
		 */
		tb_switch_dealloc_dp_resource(src_port->sw, src_port);
		/*
		 * If bandwidth on a link is < asym_threshold
		 * transition the link to symmetric.
		 */
		tb_configure_sym(tb, src_port, dst_port, true);
		/* Now we can allow the domain to runtime suspend again */
		pm_runtime_mark_last_busy(&dst_port->sw->dev);
		pm_runtime_put_autosuspend(&dst_port->sw->dev);
		pm_runtime_mark_last_busy(&src_port->sw->dev);
		pm_runtime_put_autosuspend(&src_port->sw->dev);
		fallthrough;

	case TB_TUNNEL_USB3:
		tb_reclaim_usb3_bandwidth(tb, src_port, dst_port);
		break;

	default:
		/*
		 * PCIe and DMA tunnels do not consume guaranteed
		 * bandwidth.
		 */
		break;
	}

	WARN_ON(tb_tunnel_put(tunnel));

	return 0;
}

/*
 * tb_free_invalid_tunnels() - destroy tunnels of devices that have gone away
 */
static int tb_free_invalid_tunnels(struct tb *tb)
{
	struct tb_cm *tcm = tb_priv(tb);
	struct tb_tunnel *tunnel;
	struct tb_tunnel *n;
	int res, ret = 0;

	list_for_each_entry_safe(tunnel, n, &tcm->tunnel_list, list) {
		if (!tb_tunnel_is_invalid(tunnel))
			continue;

		res = tb_deactivate_and_free_tunnel(tunnel);
		if (res && !ret)
			ret = res;
	}

	return ret;
}

static int tb_retry_quarantined_tunnels(struct tb *tb)
{
	struct tb_cm *tcm = tb_priv(tb);
	struct tb_tunnel *tunnel, *n;
	int res, ret = 0;

	list_for_each_entry_safe(tunnel, n, &tcm->tunnel_list, list) {
		if (!tunnel->cleanup_only &&
		    tunnel->state != TB_TUNNEL_TEARDOWN_FAILED)
			continue;

		res = tb_deactivate_and_free_tunnel(tunnel);
		if (res && !ret)
			ret = res;
	}

	return ret;
}

static bool tb_has_invalid_tunnels(struct tb *tb)
{
	struct tb_cm *tcm = tb_priv(tb);
	struct tb_tunnel *tunnel;

	list_for_each_entry(tunnel, &tcm->tunnel_list, list) {
		if (tb_tunnel_is_invalid(tunnel))
			return true;
	}

	return false;
}

/*
 * tb_free_unplugged_children() - traverse hierarchy and free unplugged switches
 */
static void tb_free_unplugged_children(struct tb_switch *sw)
{
	struct tb_port *port;

	tb_switch_for_each_port(sw, port) {
		if (!tb_port_has_remote(port))
			continue;

		if (port->remote->sw->is_unplugged) {
			/* Paths hold raw port pointers, so topology must outlive them. */
			if (tb_has_invalid_tunnels(sw->tb)) {
				tb_port_warn(port,
					     "retaining unplugged topology referenced by unresolved tunnel\n");
				continue;
			}
			tb_retimer_remove_all(port);
			tb_remove_dp_resources(port->remote->sw);
			tb_switch_unconfigure_link(port->remote->sw);
			tb_switch_set_link_width(port->remote->sw,
						 TB_LINK_WIDTH_SINGLE);
			tb_switch_remove(port->remote->sw);
			port->remote = NULL;
			if (port->dual_link_port)
				port->dual_link_port->remote = NULL;
		} else {
			tb_free_unplugged_children(port->remote->sw);
		}
	}
}

static struct tb_port *tb_find_pcie_down(struct tb_switch *sw,
					 const struct tb_port *port)
{
	struct tb_port *down = NULL;

	/*
	 * To keep plugging devices consistently in the same PCIe
	 * hierarchy, do mapping here for switch downstream PCIe ports.
	 */
	if (tb_switch_is_usb4(sw)) {
		down = usb4_switch_map_pcie_down(sw, port);
	} else if (!tb_route(sw)) {
		int phy_port = tb_phy_port_from_link(port->port);
		int index;

		/*
		 * Hard-coded Thunderbolt port to PCIe down port mapping
		 * per controller.
		 */
		if (tb_switch_is_cactus_ridge(sw) ||
		    tb_switch_is_alpine_ridge(sw))
			index = !phy_port ? 6 : 7;
		else if (tb_switch_is_falcon_ridge(sw))
			index = !phy_port ? 6 : 8;
		else if (tb_switch_is_titan_ridge(sw))
			index = !phy_port ? 8 : 9;
		else
			goto out;

		/* Validate the hard-coding */
		if (WARN_ON(index > sw->config.max_port_number))
			goto out;

		down = &sw->ports[index];
	}

	if (down) {
		if (WARN_ON(!tb_port_is_pcie_down(down)))
			goto out;
		if (tb_pci_port_is_enabled(down))
			goto out;

		return down;
	}

out:
	return tb_find_unused_port(sw, TB_TYPE_PCIE_DOWN);
}

static struct tb_port *tb_find_dp_out(struct tb *tb, struct tb_port *in)
{
	struct tb_port *host_port, *port;
	struct tb_cm *tcm = tb_priv(tb);

	host_port = tb_route(in->sw) ?
		tb_port_at(tb_route(in->sw), tb->root_switch) : NULL;

	list_for_each_entry(port, &tcm->dp_resources, list) {
		if (!tb_port_is_dpout(port))
			continue;

		if (tb_port_is_enabled(port)) {
			tb_port_dbg(port, "DP OUT in use\n");
			continue;
		}

		/* Needs to be on different routers */
		if (in->sw == port->sw) {
			tb_port_dbg(port, "skipping DP OUT on same router\n");
			continue;
		}

		tb_port_dbg(port, "DP OUT available\n");

		/*
		 * Keep the DP tunnel under the topology starting from
		 * the same host router downstream port.
		 */
		if (host_port && tb_route(port->sw)) {
			struct tb_port *p;

			p = tb_port_at(tb_route(port->sw), tb->root_switch);
			if (p != host_port)
				continue;
		}

		return port;
	}

	return NULL;
}

static void tb_dp_tunnel_active(struct tb_tunnel *tunnel, void *data)
{
	struct tb_port *in = tunnel->src_port;
	struct tb_port *out = tunnel->dst_port;
	struct tb *tb = data;

	mutex_lock(&tb->lock);
	if (tb_tunnel_is_active(tunnel)) {
		int consumed_up, consumed_down, ret;

		tb_tunnel_dbg(tunnel, "DPRX capabilities read completed\n");

		/* If fail reading tunnel's consumed bandwidth, tear it down */
		ret = tb_tunnel_consumed_bandwidth(tunnel, &consumed_up,
						   &consumed_down);
		if (ret) {
			tb_tunnel_warn(tunnel,
				       "failed to read consumed bandwidth, tearing down\n");
			ret = tb_deactivate_and_free_tunnel(tunnel);
			if (ret)
				tb_warn(tb,
					"DP tunnel teardown failed (%d), quarantining tunnel\n",
					ret);
		} else {
			tb_reclaim_usb3_bandwidth(tb, in, out);
			/*
			 * Transition the links to asymmetric if the
			 * consumption exceeds the threshold.
			 */
			tb_configure_asym(tb, in, out, consumed_up,
					  consumed_down);
			/*
			 * Update the domain with the new bandwidth
			 * estimation.
			 */
			tb_recalc_estimated_bandwidth(tb);
			/*
			 * In case DP tunnel exists, change host
			 * router's 1st children TMU mode to HiFi for
			 * CL0s to work.
			 */
			tb_increase_tmu_accuracy(tunnel);
		}
	} else {
		struct tb_port *in = tunnel->src_port;

		/*
		 * This tunnel failed to establish. This means DPRX
		 * negotiation most likely did not complete which
		 * happens either because there is no graphics driver
		 * loaded or not all DP cables where connected to the
		 * discrete router.
		 *
		 * In both cases we remove the DP IN adapter from the
		 * available resources as it is not usable. This will
		 * also tear down the tunnel and try to re-use the
		 * released DP OUT.
		 *
		 * It will be added back only if there is hotplug for
		 * the DP IN again.
		 */
		tb_tunnel_warn(tunnel, "not active, tearing down\n");
		if (tb_dp_resource_unavailable(tb, in,
					       "DPRX negotiation failed"))
			tb_warn(tb,
				"failed to tear down unusable DP resource; tunnel quarantined\n");
	}
	mutex_unlock(&tb->lock);

	tb_domain_put(tb);
}

static void tb_tunnel_one_dp(struct tb *tb, struct tb_port *in,
			     struct tb_port *out)
{
	int available_up, available_down, ret, link_nr;
	struct tb_cm *tcm = tb_priv(tb);
	struct tb_tunnel *tunnel;

	/*
	 * This is only applicable to links that are not bonded (so
	 * when Thunderbolt 1 hardware is involved somewhere in the
	 * topology). For these try to share the DP bandwidth between
	 * the two lanes.
	 */
	link_nr = 1;
	list_for_each_entry(tunnel, &tcm->tunnel_list, list) {
		if (tb_tunnel_is_dp(tunnel)) {
			link_nr = 0;
			break;
		}
	}

	/*
	 * DP stream needs the domain to be active so runtime resume
	 * both ends of the tunnel.
	 *
	 * This should bring the routers in the middle active as well
	 * and keeps the domain from runtime suspending while the DP
	 * tunnel is active.
	 */
	pm_runtime_get_sync(&in->sw->dev);
	pm_runtime_get_sync(&out->sw->dev);

	if (tb_switch_alloc_dp_resource(in->sw, in)) {
		tb_port_dbg(in, "no resource available for DP IN, not tunneling\n");
		goto err_rpm_put;
	}

	if (!tb_attach_bandwidth_group(tcm, in, out))
		goto err_dealloc_dp;

	/* Make all unused USB3 bandwidth available for the new DP tunnel */
	ret = tb_release_unused_usb3_bandwidth(tb, in, out);
	if (ret) {
		tb_warn(tb, "failed to release unused bandwidth\n");
		goto err_detach_group;
	}

	ret = tb_available_bandwidth(tb, in, out, &available_up, &available_down,
				     true);
	if (ret) {
		tb_tunnel_event(tb, TB_TUNNEL_NO_BANDWIDTH, TB_TUNNEL_DP, in, out);
		goto err_reclaim_usb;
	}

	tb_dbg(tb, "available bandwidth for new DP tunnel %u/%u Mb/s\n",
	       available_up, available_down);

	tunnel = tb_tunnel_alloc_dp(tb, in, out, link_nr, available_up,
				    available_down, tb_dp_tunnel_active,
				    tb_domain_get(tb));
	if (!tunnel) {
		tb_port_dbg(out, "could not allocate DP tunnel\n");
		goto err_reclaim_usb;
	}

	list_add_tail(&tunnel->list, &tcm->tunnel_list);

	ret = tb_tunnel_activate(tunnel);
	if (ret && ret != -EINPROGRESS) {
		tb_port_info(out, "DP tunnel activation failed, aborting\n");
		if (ret == -EUCLEAN) {
			/* No deferred callback will release this reference. */
			tunnel->callback = NULL;
			tunnel->callback_data = NULL;
			tb_domain_put(tb);
			mod_delayed_work(tb->wq, &tcm->remove_work,
					 msecs_to_jiffies(1000));
			return;
		}
		list_del(&tunnel->list);
		goto err_free;
	}

	return;

err_free:
	tb_tunnel_put(tunnel);
err_reclaim_usb:
	tb_reclaim_usb3_bandwidth(tb, in, out);
	tb_domain_put(tb);
err_detach_group:
	tb_detach_bandwidth_group(in);
err_dealloc_dp:
	tb_switch_dealloc_dp_resource(in->sw, in);
err_rpm_put:
	pm_runtime_mark_last_busy(&out->sw->dev);
	pm_runtime_put_autosuspend(&out->sw->dev);
	pm_runtime_mark_last_busy(&in->sw->dev);
	pm_runtime_put_autosuspend(&in->sw->dev);
}

static void tb_tunnel_dp(struct tb *tb)
{
	struct tb_cm *tcm = tb_priv(tb);
	struct tb_port *port, *in, *out;

	if (tb_tunnels_quarantined(tb)) {
		tb_warn(tb, "tunnel ownership unresolved, not creating DP tunnel\n");
		return;
	}

	if (!tb_acpi_may_tunnel_dp()) {
		tb_dbg(tb, "DP tunneling disabled, not creating tunnel\n");
		return;
	}

	/*
	 * Find pair of inactive DP IN and DP OUT adapters and then
	 * establish a DP tunnel between them.
	 */
	tb_dbg(tb, "looking for DP IN <-> DP OUT pairs:\n");

	in = NULL;
	out = NULL;
	list_for_each_entry(port, &tcm->dp_resources, list) {
		if (!tb_port_is_dpin(port))
			continue;

		if (tb_port_is_enabled(port)) {
			tb_port_dbg(port, "DP IN in use\n");
			continue;
		}

		in = port;
		tb_port_dbg(in, "DP IN available\n");

		out = tb_find_dp_out(tb, port);
		if (out)
			tb_tunnel_one_dp(tb, in, out);
		else
			tb_port_dbg(in, "no suitable DP OUT adapter available, not tunneling\n");
	}

	if (!in)
		tb_dbg(tb, "no suitable DP IN adapter available, not tunneling\n");
}

static void tb_enter_redrive(struct tb_port *port)
{
	struct tb_switch *sw = port->sw;

	if (!(sw->quirks & QUIRK_KEEP_POWER_IN_DP_REDRIVE))
		return;

	/*
	 * If we get hot-unplug for the DP IN port of the host router
	 * and the DP resource is not available anymore it means there
	 * is a monitor connected directly to the Type-C port and we are
	 * in "redrive" mode. For this to work we cannot enter RTD3 so
	 * we bump up the runtime PM reference count here.
	 */
	if (!tb_port_is_dpin(port))
		return;
	if (tb_route(sw))
		return;
	if (!tb_switch_query_dp_resource(sw, port)) {
		port->redrive = true;
		pm_runtime_get(&sw->dev);
		tb_port_dbg(port, "enter redrive mode, keeping powered\n");
	}
}

static void tb_exit_redrive(struct tb_port *port)
{
	struct tb_switch *sw = port->sw;

	if (!(sw->quirks & QUIRK_KEEP_POWER_IN_DP_REDRIVE))
		return;

	if (!tb_port_is_dpin(port))
		return;
	if (tb_route(sw))
		return;
	if (port->redrive && tb_switch_query_dp_resource(sw, port)) {
		port->redrive = false;
		pm_runtime_put(&sw->dev);
		tb_port_dbg(port, "exit redrive mode\n");
	}
}

static void tb_switch_enter_redrive(struct tb_switch *sw)
{
	struct tb_port *port;

	tb_switch_for_each_port(sw, port)
		tb_enter_redrive(port);
}

/*
 * Called during system and runtime suspend to forcefully exit redrive
 * mode without querying whether the resource is available.
 */
static void tb_switch_exit_redrive(struct tb_switch *sw)
{
	struct tb_port *port;

	if (!(sw->quirks & QUIRK_KEEP_POWER_IN_DP_REDRIVE))
		return;

	tb_switch_for_each_port(sw, port) {
		if (!tb_port_is_dpin(port))
			continue;

		if (port->redrive) {
			port->redrive = false;
			pm_runtime_put(&sw->dev);
			tb_port_dbg(port, "exit redrive mode\n");
		}
	}
}

static int tb_dp_resource_unavailable(struct tb *tb, struct tb_port *port,
				      const char *reason)
{
	struct tb_port *in, *out;
	struct tb_tunnel *tunnel;
	int ret;

	if (tb_port_is_dpin(port)) {
		tb_port_dbg(port, "DP IN resource unavailable: %s\n", reason);
		in = port;
		out = NULL;
	} else {
		tb_port_dbg(port, "DP OUT resource unavailable: %s\n", reason);
		in = NULL;
		out = port;
	}

	tunnel = tb_find_tunnel(tb, TB_TUNNEL_DP, in, out);
	if (tunnel) {
		ret = tb_deactivate_and_free_tunnel(tunnel);
		if (ret)
			return ret;
	} else {
		tb_enter_redrive(port);
	}
	list_del_init(&port->list);

	/*
	 * See if there is another DP OUT port that can be used for
	 * to create another tunnel.
	 */
	tb_recalc_estimated_bandwidth(tb);
	tb_tunnel_dp(tb);
	return 0;
}

static void tb_dp_resource_available(struct tb *tb, struct tb_port *port)
{
	struct tb_cm *tcm = tb_priv(tb);
	struct tb_port *p;

	if (tb_port_is_enabled(port))
		return;

	list_for_each_entry(p, &tcm->dp_resources, list) {
		if (p == port)
			return;
	}

	tb_port_dbg(port, "DP %s resource available after hotplug\n",
		    tb_port_is_dpin(port) ? "IN" : "OUT");
	list_add_tail(&port->list, &tcm->dp_resources);
	tb_exit_redrive(port);

	/* Look for suitable DP IN <-> DP OUT pairs now */
	tb_tunnel_dp(tb);
}

static int tb_disconnect_and_release_dp(struct tb *tb)
{
	struct tb_cm *tcm = tb_priv(tb);
	struct tb_tunnel *tunnel, *n;
	int res, ret = 0;

	/*
	 * Tear down all DP tunnels and release their resources. They
	 * will be re-established after resume based on plug events.
	 */
	list_for_each_entry_safe_reverse(tunnel, n, &tcm->tunnel_list, list) {
		if (!tb_tunnel_is_dp(tunnel))
			continue;

		res = tb_deactivate_and_free_tunnel(tunnel);
		if (res && !ret)
			ret = res;
	}
	if (ret)
		return ret;

	while (!list_empty(&tcm->dp_resources)) {
		struct tb_port *port;

		port = list_first_entry(&tcm->dp_resources,
					struct tb_port, list);
		list_del_init(&port->list);
	}

	return 0;
}

static int tb_disconnect_pci(struct tb *tb, struct tb_switch *sw)
{
	struct tb_tunnel *tunnel;
	struct tb_port *up;

	up = tb_switch_find_port(sw, TB_TYPE_PCIE_UP);
	if (WARN_ON(!up))
		return -ENODEV;

	tunnel = tb_find_tunnel(tb, TB_TUNNEL_PCI, NULL, up);
	if (WARN_ON(!tunnel))
		return -ENODEV;

	tb_switch_xhci_disconnect(sw);

	return tb_deactivate_and_free_tunnel(tunnel);
}

static int tb_tunnel_pci(struct tb *tb, struct tb_switch *sw)
{
	struct tb_port *up, *down, *port;
	struct tb_cm *tcm = tb_priv(tb);
	struct tb_tunnel *tunnel;
	int ret;

	if (tb_tunnels_quarantined(tb))
		return -EUCLEAN;

	up = tb_switch_find_port(sw, TB_TYPE_PCIE_UP);
	if (!up)
		return 0;

	/*
	 * Look up available down port. Since we are chaining it should
	 * be found right above this switch.
	 */
	port = tb_switch_downstream_port(sw);
	down = tb_find_pcie_down(tb_switch_parent(sw), port);
	if (!down)
		return 0;

	tunnel = tb_tunnel_alloc_pci(tb, up, down);
	if (!tunnel)
		return -ENOMEM;

	ret = tb_tunnel_activate(tunnel);
	if (ret) {
		tb_port_info(up,
			     "PCIe tunnel activation failed, aborting\n");
		if (ret == -EUCLEAN) {
			list_add_tail(&tunnel->list, &tcm->tunnel_list);
			mod_delayed_work(tb->wq, &tcm->remove_work,
					 msecs_to_jiffies(1000));
			return ret;
		}
		tb_tunnel_put(tunnel);
		return ret;
	}

	/*
	 * PCIe L1 is needed to enable CL0s for Titan Ridge so enable it
	 * here.
	 */
	if (tb_switch_pcie_l1_enable(sw))
		tb_sw_warn(sw, "failed to enable PCIe L1 for Titan Ridge\n");

	if (tb_switch_xhci_connect(sw))
		tb_sw_warn(sw, "failed to connect xHCI\n");

	list_add_tail(&tunnel->list, &tcm->tunnel_list);
	return 0;
}

static int tb_approve_xdomain_paths(struct tb *tb, struct tb_xdomain *xd,
				    int transmit_path, int transmit_ring,
				    int receive_path, int receive_ring)
{
	struct tb_cm *tcm = tb_priv(tb);
	struct tb_port *nhi_port, *dst_port;
	struct tb_tunnel *tunnel;
	struct tb_switch *sw;
	int ret;

	sw = tb_to_switch(xd->dev.parent);
	dst_port = tb_port_at(xd->route, sw);
	nhi_port = tb_switch_find_port(tb->root_switch, TB_TYPE_NHI);

	mutex_lock(&tb->lock);
	if (tb_tunnels_quarantined(tb)) {
		ret = -EUCLEAN;
		goto err_unlock;
	}

	/*
	 * When tunneling DMA paths the link should not enter CL states
	 * so disable them now.
	 */
	tb_disable_clx(sw);

	tunnel = tb_tunnel_alloc_dma(tb, nhi_port, dst_port, transmit_path,
				     transmit_ring, receive_path, receive_ring);
	if (!tunnel) {
		ret = -ENOMEM;
		goto err_clx;
	}

	ret = tb_tunnel_activate(tunnel);
	if (ret) {
		tb_port_info(nhi_port,
			     "DMA tunnel activation failed, aborting\n");
		if (tunnel->state == TB_TUNNEL_TEARDOWN_FAILED) {
			/* Keep ambiguous path and HopID ownership discoverable. */
			list_add_tail(&tunnel->list, &tcm->tunnel_list);
			mod_delayed_work(tb->wq, &tcm->remove_work,
					 msecs_to_jiffies(1000));
			ret = -EUCLEAN;
			goto err_unlock;
		}
		goto err_free;
	}

	list_add_tail(&tunnel->list, &tcm->tunnel_list);
	mutex_unlock(&tb->lock);
	return 0;

err_free:
	tb_tunnel_put(tunnel);
err_clx:
	tb_enable_clx(sw);
err_unlock:
	mutex_unlock(&tb->lock);

	return ret;
}

static int __tb_disconnect_xdomain_paths(struct tb *tb, struct tb_xdomain *xd,
					 int transmit_path, int transmit_ring,
					 int receive_path, int receive_ring)
{
	struct tb_cm *tcm = tb_priv(tb);
	struct tb_port *nhi_port, *dst_port;
	struct tb_tunnel *tunnel, *n;
	struct tb_switch *sw;
	int res, ret = 0;

	sw = tb_to_switch(xd->dev.parent);
	dst_port = tb_port_at(xd->route, sw);
	nhi_port = tb_switch_find_port(tb->root_switch, TB_TYPE_NHI);

	list_for_each_entry_safe(tunnel, n, &tcm->tunnel_list, list) {
		if (!tb_tunnel_is_dma(tunnel))
			continue;
		if (tunnel->src_port != nhi_port || tunnel->dst_port != dst_port)
			continue;

		if (tb_tunnel_match_dma(tunnel, transmit_path, transmit_ring,
					receive_path, receive_ring)) {
			res = tb_deactivate_and_free_tunnel(tunnel);
			if (res && !ret)
				ret = res;
		}
	}

	/*
	 * Try to re-enable CL states now, it is OK if this fails
	 * because we may still have another DMA tunnel active through
	 * the same host router USB4 downstream port.
	 */
	if (!ret)
		tb_enable_clx(sw);

	return ret;
}

static int tb_disconnect_xdomain_paths(struct tb *tb, struct tb_xdomain *xd,
				       int transmit_path, int transmit_ring,
				       int receive_path, int receive_ring)
{
	int ret = 0;

	if (!xd->is_unplugged) {
		mutex_lock(&tb->lock);
		ret = __tb_disconnect_xdomain_paths(tb, xd, transmit_path,
						    transmit_ring, receive_path,
						    receive_ring);
		if (ret)
			WRITE_ONCE(xd->path_teardown_err, ret);
		mutex_unlock(&tb->lock);
		if (ret)
			ret = -EUCLEAN;
	} else {
		/*
		 * The service-facing contract reports ownership, not the last
		 * transport/config-space errno. Once removal has severed the
		 * topology, any recorded teardown failure means the exact tuple is
		 * still owned and cannot be retried through this dead XDomain.
		 */
		ret = xd->path_teardown_err ? -EUCLEAN : 0;
	}
	return ret;
}

static int tb_retry_xdomain_paths(struct tb *tb, struct tb_xdomain *xd,
				  int transmit_path, int transmit_ring,
				  int receive_path, int receive_ring)
{
	int ret;

	mutex_lock(&tb->lock);
	ret = __tb_disconnect_xdomain_paths(tb, xd, transmit_path,
					    transmit_ring, receive_path,
					    receive_ring);
	if (!ret)
		WRITE_ONCE(xd->path_teardown_err, 0);
	mutex_unlock(&tb->lock);
	return ret;
}

#if IS_ENABLED(CONFIG_USB4_KUNIT_TEST)
int tb_test_disconnect_xdomain_paths(struct tb *tb, struct tb_xdomain *xd)
{
	return tb_disconnect_xdomain_paths(tb, xd, -1, -1, -1, -1);
}
#endif

static int tb_check_xdomain_paths_active(struct tb *tb, struct tb_xdomain *xd,
					 int transmit_path, int transmit_ring,
					 int receive_path, int receive_ring)
{
	struct tb_cm *tcm = tb_priv(tb);
	struct tb_port *nhi_port, *dst_port;
	struct tb_tunnel *tunnel;
	struct tb_switch *sw;
	int ret = 0;

	sw = tb_to_switch(xd->dev.parent);
	dst_port = tb_port_at(xd->route, sw);
	nhi_port = tb_switch_find_port(tb->root_switch, TB_TYPE_NHI);

	mutex_lock(&tb->lock);
	list_for_each_entry(tunnel, &tcm->tunnel_list, list) {
		if (!tb_tunnel_is_dma(tunnel))
			continue;
		if (tunnel->src_port != nhi_port || tunnel->dst_port != dst_port)
			continue;
		if (!tb_tunnel_match_dma(tunnel, transmit_path, transmit_ring,
					 receive_path, receive_ring))
			continue;
		/*
		 * The tunnel object exists; read the routers' hop entries back
		 * so a hardware/CM deactivation that happened without the
		 * consumer's knowledge (lost hotplug edge, peer reboot) is
		 * still reported as dead. See tb_tunnel_dma_hw_active().
		 */
		ret = tb_tunnel_dma_hw_active(tunnel);
		break;
	}
	mutex_unlock(&tb->lock);

	return ret;
}

/* hotplug handling */

/*
 * tb_handle_hotplug() - handle hotplug event
 *
 * Executes on tb->wq.
 */
static void tb_handle_hotplug(struct work_struct *work)
{
	struct tb_hotplug_event *ev = container_of(work, typeof(*ev), work.work);
	struct tb *tb = ev->tb;
	struct tb_cm *tcm = tb_priv(tb);
	struct tb_switch *sw;
	struct tb_port *port;

	/* Bring the domain back from sleep if it was suspended */
	pm_runtime_get_sync(&tb->dev);

	mutex_lock(&tb->lock);
	if (!tcm->hotplug_active)
		goto out; /* during init, suspend or shutdown */

	sw = tb_switch_find_by_route(tb, ev->route);
	if (!sw) {
		tb_warn(tb,
			"hotplug event from non existent switch %llx:%x (unplug: %d)\n",
			ev->route, ev->port, ev->unplug);
		goto out;
	}
	if (ev->port > sw->config.max_port_number) {
		tb_warn(tb,
			"hotplug event from non existent port %llx:%x (unplug: %d)\n",
			ev->route, ev->port, ev->unplug);
		goto put_sw;
	}
	port = &sw->ports[ev->port];
	if (tb_is_upstream_port(port)) {
		tb_dbg(tb, "hotplug event for upstream port %llx:%x (unplug: %d)\n",
		       ev->route, ev->port, ev->unplug);
		goto put_sw;
	}

	pm_runtime_get_sync(&sw->dev);

	if (ev->unplug) {
		tb_retimer_remove_all(port);

		/* Quiet window for the plug-directed retrain: a resident
		 * ICM processes the same physical unplug edge and must not
		 * be raced with a host edge (the 2026-08-22 wedge). */
		port->retrain_teardown = jiffies;

		if (tb_port_has_remote(port)) {
			int ret;

			tb_port_dbg(port, "switch unplugged\n");
			tb_sw_set_unplugged(port->remote->sw);
			ret = tb_free_invalid_tunnels(tb);
			if (ret) {
				tb_port_warn(port,
					     "tunnel teardown failed (%d), retaining unplugged topology\n",
					     ret);
				mod_delayed_work(tb->wq, &tcm->remove_work,
						 msecs_to_jiffies(1000));
				goto rpm_put;
			}
			tb_remove_dp_resources(port->remote->sw);
			tb_switch_tmu_disable(port->remote->sw);
			tb_switch_unconfigure_link(port->remote->sw);
			tb_switch_set_link_width(port->remote->sw,
						 TB_LINK_WIDTH_SINGLE);
			tb_switch_remove(port->remote->sw);
			port->remote = NULL;
			if (port->dual_link_port)
				port->dual_link_port->remote = NULL;
			/* Maybe we can create another DP tunnel */
			tb_recalc_estimated_bandwidth(tb);
			tb_tunnel_dp(tb);
		} else if (port->xdomain) {
			struct tb_xdomain *xd = tb_xdomain_get(port->xdomain);

			/*
			 * Warn, not dbg: this is the other way a peer object
			 * dies, and telling the two apart is the whole
			 * question when a link cycles. This one is a real
			 * unplug event from the fabric; the scan-replacement
			 * path above is not.
			 */
			tb_port_warn(port, "xdomain unplugged (hotplug event)\n");
			/* Preserve teardown ownership before severing topology. */
			xd->path_teardown_err =
				__tb_disconnect_xdomain_paths(tb, xd,
							      -1, -1, -1, -1);
			xd->is_unplugged = true;
			tb_xdomain_remove(xd);
			port->xdomain = NULL;
			tb_xdomain_put(xd);
			tb_port_unconfigure_xdomain(port);
		} else if (tb_port_is_dpout(port) || tb_port_is_dpin(port)) {
			if (tb_dp_resource_unavailable(tb, port,
						       "adapter unplug"))
				tb_port_warn(port,
					     "DP teardown failed; retaining resource in quarantine\n");
		} else if (!port->port) {
			tb_sw_dbg(sw, "xHCI disconnect request\n");
			tb_switch_xhci_disconnect(sw);
		} else {
			tb_port_dbg(port,
				   "got unplug event for disconnected port, ignoring\n");
		}
	} else if (port->remote) {
		tb_port_dbg(port, "got plug event for connected port, ignoring\n");
	} else if (!port->port && sw->authorized) {
		tb_sw_dbg(sw, "xHCI connect request\n");
		tb_switch_xhci_connect(sw);
	} else {
		if (tb_port_is_null(port)) {
			tb_port_dbg(port, "hotplug: scanning\n");
			tb_scan_port(port);
			if (sw == tb->root_switch &&
			    (port->remote || port->xdomain))
				tcm->icm_hint_consumed = true;
			if (!port->remote)
				tb_port_dbg(port, "hotplug: no switch found\n");
		} else if (tb_port_is_dpout(port) || tb_port_is_dpin(port)) {
			tb_dp_resource_available(tb, port);
		}
	}

rpm_put:
	pm_runtime_mark_last_busy(&sw->dev);
	pm_runtime_put_autosuspend(&sw->dev);

put_sw:
	tb_switch_put(sw);
out:
	mutex_unlock(&tb->lock);

	tb_domain_unregister_unplugged_xdomains(tb);

	pm_runtime_mark_last_busy(&tb->dev);
	pm_runtime_put_autosuspend(&tb->dev);

	kfree(ev);
}

/*
 * Re-arm lane detection on an unplugged port by toggling lane disable on both
 * lane adapters (the same recipe icm_reset_phy_port() uses at ICM init). The
 * 2026-07-10 019<->008 segment sat with BOTH ends' lane adapters reading
 * UNPLUGGED (state 7) and the CM-lock bit still set through repeated warm
 * reboots of both endpoints, with a cable present and both routers powered:
 * detection itself was latched off. A port that is genuinely empty just
 * re-arms harmlessly. Deliberately-disabled ports (TB_PORT_DISABLED) are left
 * alone.
 *
 * Never under a resident ICM (force_sw_cm): the lane bounce is a hardware
 * edge the coexisting 8051 firmware also consumes, and it races the
 * firmware's own port state machine. 2026-08-20 appmana-001: a kick on a
 * live link wedged the resident Titan Ridge ICM and hung the control path.
 * 2026-08-22 appmana-001: the kick after a REAL enclosure unplug (lane
 * state 7, peer probe dead) was followed within three seconds by a silent
 * machine freeze of the known NHI MMIO-stall class -- journald stopped
 * mid-line, no hung-task output, hard reset required. The re-arm recipe
 * exists for detection-wedged chain segments (019<->008), which run the
 * software CM natively with no resident firmware; on those nothing else
 * consumes the edge and the kick stays. Same coexistence gate as CLx
 * (tb_enable_clx()).
 */
static void tb_port_kick_detection(struct tb_port *port)
{
	if (!port_retrain)
		return;
	if (tb_force_sw_cm)
		return;
	if (!tb_port_is_null(port) || tb_is_upstream_port(port))
		return;
	if (tb_port_state(port) != TB_PORT_UNPLUGGED)
		return;

	tb_port_dbg(port, "re-arming lane detection on unplugged port\n");
	if (tb_port_disable(port))
		return;
	tb_port_disable(port->dual_link_port);
	usleep_range(10, 100);
	tb_port_enable(port);
	tb_port_enable(port->dual_link_port);
}

/*
 * tb_port_plug_retrain() - bounded plug-directed retrain of a stuck port
 * @port: Bare root null port (nothing enumerated) to consider
 * @state: Lane state the reconcile pass just sampled
 *
 * The ICM-safe replacement for the blind kick on hosts where
 * tb_port_kick_detection() is gated out (force_sw_cm, resident ICM). Two
 * stuck signatures need a host lane edge to ever produce a device:
 *
 *  (a) detection latched off: the lane samples UNPLUGGED forever with a
 *      powered peer on the cable (019<->008 class; ASM246x enclosures).
 *      Under a resident ICM the ONLY plug signal is the firmware's own
 *      connect notification (tcm->icm_hint) -- the lane never moves.
 *  (b) half-trained: the lane parks at CONNECTING and never reaches UP
 *      (live appmana-001 port 0:4, 2026-08-22: "failed to reach state
 *      TB_PORT_UP. Ignoring port..."), which is neither present nor gone,
 *      so the reconcile ignores it forever. The parked state itself is
 *      the presence signal.
 *
 * Safety under the resident ICM (the 05d1e4c wedge class): both observed
 * wedges were edges issued while the firmware's port state machine was
 * mid-transition -- on a live link (2026-08-20) and 3 s after a real
 * unplug (2026-08-22). So an edge is issued only when the firmware is
 * provably quiescent on this port: the lane sample has been stable for
 * TB_PLUG_RETRAIN_QUIET_MS, no teardown inside the window, the ICM's own
 * notification has aged past it, and attempts are spaced by it. Live and
 * CLx states are never touched. Attempts are capped per episode so a dead
 * enclosure gets a bounded number of edges and a clean log, not a bounce
 * loop. Kept in lockstep with cm_plug_retrain() in
 * tests/negotiation_model.h.
 */
static void tb_port_connector_replug_start(struct tb *tb, struct tb_port *port,
					   bool present);

static void tb_port_plug_retrain(struct tb *tb, struct tb_port *port, int state)
{
	struct tb_cm *tcm = tb_priv(tb);
	struct tb_port *lane1 = port->dual_link_port;
	unsigned long quiet = msecs_to_jiffies(TB_PLUG_RETRAIN_QUIET_MS);
	bool lane1_active = false;

	if (!plug_retrain)
		return;
	if (!tb_port_is_null(port) || tb_is_upstream_port(port))
		return;
	if (state != TB_PORT_CONNECTING && state != TB_PORT_UNPLUGGED)
		return;

	if (lane1) {
		int lane1_state = tb_port_state(lane1);

		if (lane1_state < 0)
			return;
		if (lane1_state != lane1->retrain_last_state) {
			lane1->retrain_last_state = lane1_state;
			lane1->retrain_state_since = jiffies;
		}
		lane1_active = lane1_state == TB_PORT_CONNECTING ||
			       lane1_state == TB_PORT_UP ||
			       (lane1_state >= TB_PORT_TX_CL0S &&
				lane1_state <= TB_PORT_CL2);
	}

	/*
	 * Reset exhausted budgets once the connector has genuinely sat
	 * unplugged for TB_PLUG_RETRAIN_IDLE_RESET_MS, before any icm_hint
	 * early return can skip the reset and dead-latch future plugs.
	 */
	if (state == TB_PORT_UNPLUGGED && !lane1_active &&
	    time_after(jiffies, port->retrain_state_since +
		       msecs_to_jiffies(TB_PLUG_RETRAIN_IDLE_RESET_MS))) {
		port->retrain_attempts = 0;
		port->replug_attempts = 0;
	}

	if (time_before(jiffies, port->retrain_state_since + quiet))
		return;
	if (lane1_active &&
	    time_before(jiffies, lane1->retrain_state_since + quiet))
		return;
	if (time_before(jiffies, port->retrain_teardown + quiet))
		return;
	if (time_before(jiffies, port->retrain_last_attempt + quiet))
		return;

	if (state == TB_PORT_UNPLUGGED && !lane1_active) {
		/*
		 * Plug-directed only: an UNPLUGGED connector (both lanes
		 * unplugged) is indistinguishable from an empty port, so it
		 * is bounced only on the resident ICM's aged connect
		 * notification, once per notification. When lane 1 is
		 * already CONNECTING/UP on an unenumerated connector,
		 * hardware is provably attached with a skewed train.
		 */
		if (!tcm->icm_hint || tcm->icm_hint_consumed)
			return;
		if (time_before(jiffies, tcm->icm_hint_at + quiet))
			return;
		if (time_after(jiffies, tcm->icm_hint_at +
			       msecs_to_jiffies(TB_PLUG_RETRAIN_HINT_MAX_MS)))
			return;
		if (time_after_eq(port->retrain_last_attempt, tcm->icm_hint_at))
			return;
	} else if (tcm->icm_hint &&
		   time_before(jiffies, tcm->icm_hint_at + quiet)) {
		/* A fresh firmware notification: the ICM may be mid-transition. */
		return;
	}

	if (port->retrain_attempts >= TB_PLUG_RETRAIN_MAX_ATTEMPTS) {
		tb_port_connector_replug_start(tb, port,
					       state == TB_PORT_CONNECTING ||
					       lane1_active);
		return;
	}

	port->retrain_attempts++;
	port->retrain_last_attempt = jiffies;
	tcm->last_retrain_at = jiffies;
	tb_port_warn(port,
		     "plug-directed lane retrain %u/%u (lane state %d)\n",
		     port->retrain_attempts, TB_PLUG_RETRAIN_MAX_ATTEMPTS,
		     state);
	if (tb_port_disable(port))
		return;
	tb_port_disable(port->dual_link_port);
	usleep_range(10, 100);
	tb_port_enable(port);
	tb_port_enable(port->dual_link_port);
}

/*
 * tb_port_connector_replug_start() - begin a full-connector software replug
 * @tb: Domain
 * @port: Primary lane adapter of the stuck connector
 * @present: Hardware presence is proven on the stuck lane(s)
 *
 * Escalation for an exhausted single-pulse retrain budget on either a
 * half-trained secondary lane (degraded x1 link) or a stuck primary lane
 * (live 2026-12-15 appmana-001 Razer TB4 Dock: primary lane 0:1 stuck at
 * CONNECTING while secondary lane 0:2 trained to UP). Sub-ms pulses do
 * not cause the peer router to drop link and restart its connector
 * handshake; holding both lanes disabled for TB_CONNECTOR_REPLUG_HOLD_MS
 * and re-enabling them together does.
 *
 * Keys ONLY on proven hardware presence (@present); an empty port or a
 * working single-lane cable is never touched. Kept in lockstep with
 * cm_connector_replug_start() in tests/negotiation_model.h.
 */
static void tb_port_connector_replug_start(struct tb *tb, struct tb_port *port,
					   bool present)
{
	struct tb_cm *tcm = tb_priv(tb);

	if (!present)
		return;
	if (port->replug_phase != TB_REPLUG_IDLE)
		return;
	if (time_before(jiffies, port->replug_last_attempt +
			msecs_to_jiffies(TB_PLUG_RETRAIN_QUIET_MS)))
		return;
	if (port->replug_attempts >= TB_CONNECTOR_REPLUG_MAX_ATTEMPTS) {
		if (!(port->remote || port->xdomain) ||
		    time_before(jiffies, port->replug_last_attempt +
				msecs_to_jiffies(TB_CONNECTOR_REPLUG_IDLE_RESET_MS)))
			return;
		port->replug_attempts = 0;
	}

	port->replug_attempts++;
	port->replug_last_attempt = jiffies;
	tcm->last_retrain_at = jiffies;
	port->replug_phase = TB_REPLUG_TEARDOWN;
	if (port->remote || port->xdomain) {
		port->reconcile_synth = TB_RECONCILE_UNPLUG;
		tb_port_warn(port,
			     "connector replug %u/%u: secondary lane needs a full-connector train; tearing down\n",
			     port->replug_attempts,
			     TB_CONNECTOR_REPLUG_MAX_ATTEMPTS);
		tb_queue_hotplug(tb, tb_route(port->sw), port->port, true);
	} else {
		port->reconcile_synth = TB_RECONCILE_NONE;
		tb_port_warn(port,
			     "connector replug %u/%u: primary lane stuck; issuing full-connector train\n",
			     port->replug_attempts,
			     TB_CONNECTOR_REPLUG_MAX_ATTEMPTS);
	}
}

/*
 * tb_port_connector_replug_step() - step an in-flight connector replug
 * @tb: Domain
 * @port: Primary lane adapter with a replug episode in flight
 *
 * TEARDOWN: wait (bounded) for the queued synthesized unplug to land so
 * the software topology below the connector is gone -- a bounce of an
 * enumerated primary is the 2026-08-20 wedge and stays forbidden -- then
 * disable BOTH lane adapters together.
 *
 * HELD: keep the lanes down for the full hold, extended while a fresh
 * resident-ICM notification is in flight (re-enabling into the
 * firmware's busy window is the 2026-08-22 wedge recipe), then enable
 * both together. The fresh full-connector train rejoins the normal
 * reconcile flow: lane UP with nothing enumerated synthesizes a plug and
 * enumeration bonds the trained pair. Kept in lockstep with
 * cm_connector_replug_step() in tests/negotiation_model.h.
 */
static void tb_port_connector_replug_step(struct tb *tb, struct tb_port *port)
{
	struct tb_port *lane1 = port->dual_link_port;
	struct tb_cm *tcm = tb_priv(tb);

	switch (port->replug_phase) {
	case TB_REPLUG_TEARDOWN:
		if (port->remote || port->xdomain) {
			/* The queued synthesized unplug has not landed yet. */
			if (time_after(jiffies, port->replug_last_attempt +
				       msecs_to_jiffies(TB_PLUG_RETRAIN_QUIET_MS))) {
				tb_port_warn(port,
					     "connector replug: teardown did not complete; aborting\n");
				port->replug_phase = TB_REPLUG_IDLE;
			}
			return;
		}
		tb_port_warn(port, "connector replug: holding both lanes down\n");
		if (tb_port_disable(port)) {
			port->replug_phase = TB_REPLUG_IDLE;
			return;
		}
		if (lane1)
			tb_port_disable(lane1);
		port->replug_hold_since = jiffies;
		tcm->last_retrain_at = jiffies;
		port->replug_phase = TB_REPLUG_HELD;
		return;
	case TB_REPLUG_HELD:
		if (time_before(jiffies, port->replug_hold_since +
				msecs_to_jiffies(TB_CONNECTOR_REPLUG_HOLD_MS)))
			return;
		/* A fresh firmware notification: extend the hold. */
		if (tcm->icm_hint &&
		    time_before(jiffies, tcm->icm_hint_at +
				msecs_to_jiffies(TB_PLUG_RETRAIN_QUIET_MS)))
			return;
		tb_port_warn(port, "connector replug: re-enabling both lanes\n");
		tb_port_enable(port);
		if (lane1) {
			tb_port_enable(lane1);
			lane1->retrain_last_attempt = jiffies;
		}
		tcm->last_retrain_at = jiffies;
		port->replug_last_attempt = jiffies;
		port->retrain_last_attempt = jiffies;
		port->retrain_state_since = jiffies;
		port->replug_phase = TB_REPLUG_IDLE;
		return;
	}
}

/*
 * tb_port_lane1_recover() - recover a degraded x1 link's secondary lane
 * @tb: Domain
 * @port: Primary lane adapter with an enumerated remote router
 *
 * The live appmana-001 0-3/0:4 signature (2026-08-22): the enclosure's
 * router enumerates on lane 0, but lane 1 parks at CONNECTING, so
 * tb_switch_lane_bonding_enable() fails once at enumeration ("0:4:
 * failed to reach state TB_PORT_UP. Ignoring port..." is its
 * tb_wait_for_port() on the dual_link_port) and the link runs degraded
 * at x1 forever: neither the lane nor the bonding is ever retried
 * upstream. On this enclosure the degraded link's PCIe payload never
 * comes up at all ("Slot(4): No link" on an activated tunnel).
 *
 * Two bounded recoveries, same quiet-window discipline as
 * tb_port_plug_retrain():
 *
 *  - lane 1 parked at CONNECTING: bounce the SECONDARY lane adapter
 *    only. The primary -- carrying the router and its tunnels -- is
 *    never touched: a full-connector bounce of a live link is the
 *    2026-08-20 resident-ICM wedge and stays forbidden. The firmware's
 *    per-connector state machine is settled (lane 0 stable UP, no
 *    fresh notification), which is the regime the bounded edge is
 *    allowed in.
 *  - lane 1 UP but the link still x1: re-run lane bonding via
 *    tb_switch_set_link_width(TB_LINK_WIDTH_DUAL) (no lane edge at
 *    all). Upstream attempts bonding only at enumeration.
 *
 * Budget and stamps live on the SECONDARY lane adapter's retrain
 * fields. Kept in lockstep with cm_lane1_recover() in
 * tests/negotiation_model.h.
 */
static void tb_port_lane1_recover(struct tb *tb, struct tb_port *port)
{
	unsigned long quiet = msecs_to_jiffies(TB_PLUG_RETRAIN_QUIET_MS);
	struct tb_port *lane1 = port->dual_link_port;
	struct tb_cm *tcm = tb_priv(tb);
	int state;

	if (!plug_retrain || !lane1 || !port->remote)
		return;
	if (port->bonded) {
		lane1->retrain_attempts = 0;
		port->replug_attempts = 0;
		return;
	}

	state = tb_port_state(lane1);
	if (state < 0)
		return;
	if (state != lane1->retrain_last_state) {
		lane1->retrain_last_state = state;
		lane1->retrain_state_since = jiffies;
	}
	if (state != TB_PORT_CONNECTING && state != TB_PORT_UP)
		return;
	if (time_before(jiffies, lane1->retrain_state_since + quiet))
		return;
	if (time_before(jiffies, port->retrain_teardown + quiet))
		return;
	if (time_before(jiffies, lane1->retrain_last_attempt + quiet))
		return;
	/* A fresh firmware notification: the ICM may be mid-transition. */
	if (tcm->icm_hint &&
	    time_before(jiffies, tcm->icm_hint_at + quiet))
		return;
	if (lane1->retrain_attempts >= TB_PLUG_RETRAIN_MAX_ATTEMPTS) {
		tb_port_connector_replug_start(tb, port,
					       state == TB_PORT_CONNECTING);
		return;
	}

	lane1->retrain_attempts++;
	lane1->retrain_last_attempt = jiffies;

	if (state == TB_PORT_CONNECTING) {
		tcm->last_retrain_at = jiffies;
		tb_port_warn(lane1,
			     "secondary lane half-trained; lane-directed retrain %u/%u\n",
			     lane1->retrain_attempts,
			     TB_PLUG_RETRAIN_MAX_ATTEMPTS);
		if (tb_port_disable(lane1))
			return;
		usleep_range(10, 100);
		tb_port_enable(lane1);
		return;
	}

	tb_port_warn(lane1,
		     "secondary lane trained; enabling lane bonding %u/%u\n",
		     lane1->retrain_attempts, TB_PLUG_RETRAIN_MAX_ATTEMPTS);
	if (!tb_switch_set_link_width(port->remote->sw, TB_LINK_WIDTH_DUAL))
		lane1->retrain_attempts = 0;
}

/*
 * tb_reconcile_peer_reachable() - bounded config-space probe of the child
 * @tb: Domain
 * @port: Root null port whose enumerated child/peer to probe
 *
 * One lane-state register sample is not evidence of an unplug. Observed
 * live 2026-08-20 on appmana-001 (force_sw_cm, resident Titan Ridge ICM):
 * two seconds after the resident ICM's stray hot event, the root port's
 * LANE_ADP_CS_1 read UNPLUGGED while the freshly enumerated dock still
 * answered config space, and the synthesized unplug tore down a live PCIe
 * tunnel and kicked the PHY of a live link -- after which the resident
 * ICM wedged the control path and the domain hung. CLx transitions
 * (CL0s/CL1 was active on that link) and plain flaky reads under a
 * coexisting master produce the same lie.
 *
 * A dead peer's router is unpowered and cannot answer a read; a live one
 * answers no matter what its lane-state register momentarily reads. One
 * dword, bounded 500 ms, only on the rare suspicious poll. Kept in
 * lockstep with cm_peer_probe() in tests/negotiation_model.h.
 */
static bool tb_reconcile_peer_reachable(struct tb *tb, struct tb_port *port)
{
	struct tb_cfg_result res;
	u64 route;
	u32 dummy;

	/* Probe disabled: fall back to trusting the lane state sample. */
	if (!reconcile_probe_ms)
		return false;

	if (port->remote)
		route = tb_route(port->remote->sw);
	else if (port->xdomain)
		route = port->xdomain->route;
	else
		return false;

	res = tb_cfg_read_raw(tb->ctl, &dummy, route, 0, TB_CFG_SWITCH, 0, 1,
			      reconcile_probe_ms);
	return !res.err;
}

/*
 * tb_reconcile_work() - converge software topology to hardware lane state
 *
 * tb_handle_hotplug() is edge-triggered only. When a hot event is lost (the
 * router's port state machine wedges, the event is absorbed during
 * init/resume, or the peer dies without a detectable edge) the software
 * topology diverges from the hardware FOREVER: a stale XDomain keeps its
 * services (and usb4_rdma ib_device) registered against a dead link, and a
 * trained link stays un-enumerated. Observed live 2026-07-09/10 on
 * appmana-008: zero kernel events across its neighbour 019's reboot while the
 * port read UNPLUGGED.
 *
 * Poll each root null port and synthesize the missing edge through the normal
 * hotplug path, so all teardown/scan logic and locking is reused:
 *
 *   - XDomain/remote present but lane UNPLUGGED   -> synthesized unplug
 *   - XDomain condemned (xd->is_unplugged, e.g. a UUID re-verification
 *     mismatch from tb_xdomain_state_work())      -> synthesized unplug
 *   - lane UP but nothing enumerated              -> synthesized plug
 *
 * Kept in lockstep with cm_reconcile() in tests/negotiation_model.h; KUnit
 * tb_test_cm_reconcile_lost_unplug / tb_test_cm_reconcile_lost_plug.
 */
static void tb_reconcile_work(struct work_struct *work)
{
	struct tb_cm *tcm = container_of(work, struct tb_cm,
					 reconcile_work.work);
	struct tb *tb = tcm_to_tb(tcm);
	struct tb_port *port;
	bool active;

	pm_runtime_get_sync(&tb->dev);

	mutex_lock(&tb->lock);
	active = tcm->hotplug_active && tb->root_switch;
	if (!active)
		goto out_unlock;

	tb_switch_for_each_port(tb->root_switch, port) {
		bool present, gone;
		int state;

		if (!tb_port_is_null(port) || tb_is_upstream_port(port))
			continue;
		if (!port->cap_phy || port->disabled)
			continue;
		/* Only the primary lane adapter owns remote/xdomain. */
		if (port->dual_link_port && port->link_nr)
			continue;

		state = tb_port_state(port);
		if (state < 0) {
			/*
			 * The control channel is sick (reads to our own
			 * root switch failing). Every further read this
			 * pass would burn another timeout while holding
			 * tb->lock, starving sysfs readers (boltd, udev)
			 * into D state. Give up the whole pass and let
			 * the next poll retry a healthy channel.
			 */
			tb_port_dbg(port,
				    "lane state read failed (%d); ending reconcile pass early\n",
				    state);
			break;
		}

		present = state == TB_PORT_UP ||
			  (state >= TB_PORT_TX_CL0S && state <= TB_PORT_CL2);
		gone = state == TB_PORT_UNPLUGGED;

		/* Lane-state stability, measured in wall time across passes:
		 * the plug-directed retrain refuses to touch a port whose
		 * sample moved inside the quiet window. */
		if (state != port->retrain_last_state) {
			port->retrain_last_state = state;
			port->retrain_state_since = jiffies;
		}

		if (port->replug_phase != TB_REPLUG_IDLE) {
			tb_port_connector_replug_step(tb, port);
			continue;
		}

		if ((port->xdomain || port->remote) &&
		    (gone || (port->xdomain && port->xdomain->is_unplugged))) {
			if (port->reconcile_synth == TB_RECONCILE_UNPLUG)
				continue;
			/*
			 * A condemned XDomain (is_unplugged) is torn down on
			 * that signal alone. A bare UNPLUGGED lane sample is
			 * confirmed against the enumerated peer first: if it
			 * still answers config space the link is alive and
			 * must be left alone (see
			 * tb_reconcile_peer_reachable()).
			 */
			if (gone &&
			    !(port->xdomain && port->xdomain->is_unplugged) &&
			    tb_reconcile_peer_reachable(tb, port)) {
				tb_port_dbg(port,
					    "lane reads unplugged but peer answers config space; not synthesizing unplug\n");
				port->reconcile_synth = TB_RECONCILE_NONE;
				continue;
			}
			port->reconcile_synth = TB_RECONCILE_UNPLUG;
			port->retrain_teardown = jiffies;
			tb_port_warn(port,
				     "lost unplug: %s but lane state %d, synthesizing unplug\n",
				     port->xdomain ? "XDomain present" :
						     "router present",
				     state);
			tb_queue_hotplug(tb, tb_route(port->sw), port->port,
					 true);
			/*
			 * The segment may be detection-wedged (both ends
			 * UNPLUGGED with a live cable); give the PHY a fresh
			 * edge so the peer's port sees one too.
			 */
			if (gone)
				tb_port_kick_detection(port);
		} else if (!port->xdomain && !port->remote && present) {
			port->retrain_attempts = 0;	/* episode over */
			if (!port->dual_link_port)
				port->replug_attempts = 0;
			if (port->reconcile_synth == TB_RECONCILE_PLUG) {
				/*
				 * The synthesized plug's scan failed (a
				 * marginal link answering the lane but not
				 * config space) while the lane still reads
				 * present: retry at a bounded rate instead
				 * of latching the divergence forever.
				 */
				if (time_before(jiffies, port->plug_synth_at +
						msecs_to_jiffies(TB_PLUG_RETRAIN_QUIET_MS)))
					continue;
			}
			port->reconcile_synth = TB_RECONCILE_PLUG;
			port->plug_synth_at = jiffies;
			tb_port_warn(port,
				     "lost plug: lane state %d but nothing enumerated, synthesizing plug\n",
				     state);
			tb_queue_hotplug(tb, tb_route(port->sw), port->port,
					 false);
		} else if (!port->xdomain && !port->remote &&
			   (state == TB_PORT_CONNECTING ||
			    state == TB_PORT_UNPLUGGED)) {
			port->reconcile_synth = TB_RECONCILE_NONE;
			tb_port_plug_retrain(tb, port, state);
		} else if (port->remote && present) {
			port->reconcile_synth = TB_RECONCILE_NONE;
			tb_port_lane1_recover(tb, port);
		} else {
			port->reconcile_synth = TB_RECONCILE_NONE;
		}
	}

out_unlock:
	mutex_unlock(&tb->lock);

	pm_runtime_mark_last_busy(&tb->dev);
	pm_runtime_put_autosuspend(&tb->dev);

	/*
	 * Self-requeue only while hotplug is armed: tb_stop() runs under
	 * tb->lock, so it can only cancel_delayed_work() (non-sync); the
	 * gate guarantees no new timer is armed after stop/suspend, keeping
	 * destroy_workqueue() safe.
	 */
	if (active && port_reconcile_ms)
		queue_delayed_work(tb->wq, &tcm->reconcile_work,
				   msecs_to_jiffies(port_reconcile_ms));
}

static int tb_alloc_dp_bandwidth(struct tb_tunnel *tunnel, int *requested_up,
				 int *requested_down)
{
	int allocated_up, allocated_down, available_up, available_down, ret;
	int requested_up_corrected, requested_down_corrected, granularity;
	int max_up, max_down, max_up_rounded, max_down_rounded;
	struct tb_bandwidth_group *group;
	struct tb *tb = tunnel->tb;
	struct tb_port *in, *out;
	bool downstream;

	ret = tb_tunnel_allocated_bandwidth(tunnel, &allocated_up, &allocated_down);
	if (ret)
		return ret;

	in = tunnel->src_port;
	out = tunnel->dst_port;

	tb_tunnel_dbg(tunnel, "bandwidth allocated currently %d/%d Mb/s\n",
		      allocated_up, allocated_down);

	/*
	 * If we get rounded up request from graphics side, say HBR2 x 4
	 * that is 17500 instead of 17280 (this is because of the
	 * granularity), we allow it too. Here the graphics has already
	 * negotiated with the DPRX the maximum possible rates (which is
	 * 17280 in this case).
	 *
	 * Since the link cannot go higher than 17280 we use that in our
	 * calculations but the DP IN adapter Allocated BW write must be
	 * the same value (17500) otherwise the adapter will mark it as
	 * failed for graphics.
	 */
	ret = tb_tunnel_maximum_bandwidth(tunnel, &max_up, &max_down);
	if (ret)
		goto fail;

	ret = usb4_dp_port_granularity(in);
	if (ret < 0)
		goto fail;
	granularity = ret;

	max_up_rounded = roundup(max_up, granularity);
	max_down_rounded = roundup(max_down, granularity);

	/*
	 * This will "fix" the request down to the maximum supported
	 * rate * lanes if it is at the maximum rounded up level.
	 */
	requested_up_corrected = *requested_up;
	if (requested_up_corrected == max_up_rounded)
		requested_up_corrected = max_up;
	else if (requested_up_corrected < 0)
		requested_up_corrected = 0;
	requested_down_corrected = *requested_down;
	if (requested_down_corrected == max_down_rounded)
		requested_down_corrected = max_down;
	else if (requested_down_corrected < 0)
		requested_down_corrected = 0;

	tb_tunnel_dbg(tunnel, "corrected bandwidth request %d/%d Mb/s\n",
		      requested_up_corrected, requested_down_corrected);

	if ((*requested_up >= 0 && requested_up_corrected > max_up_rounded) ||
	    (*requested_down >= 0 && requested_down_corrected > max_down_rounded)) {
		tb_tunnel_dbg(tunnel,
			      "bandwidth request too high (%d/%d Mb/s > %d/%d Mb/s)\n",
			      requested_up_corrected, requested_down_corrected,
			      max_up_rounded, max_down_rounded);
		ret = -ENOBUFS;
		goto fail;
	}

	downstream = tb_tunnel_direction_downstream(tunnel);
	group = in->group;

	if ((*requested_up >= 0 && requested_up_corrected <= allocated_up) ||
	    (*requested_down >= 0 && requested_down_corrected <= allocated_down)) {
		if (tunnel->bw_mode) {
			int reserved;
			/*
			 * If requested bandwidth is less or equal than
			 * what is currently allocated to that tunnel we
			 * simply change the reservation of the tunnel
			 * and add the released bandwidth for the group
			 * for the next 10s. Then we release it for
			 * others to use.
			 */
			if (downstream)
				reserved = allocated_down - *requested_down;
			else
				reserved = allocated_up - *requested_up;

			if (reserved > 0) {
				group->reserved += reserved;
				tb_dbg(tb, "group %d reserved %d total %d Mb/s\n",
				       group->index, reserved, group->reserved);

				/*
				 * If it was not already pending,
				 * schedule release now. If it is then
				 * postpone it for the next 10s (unless
				 * it is already running in which case
				 * the 10s already expired and we should
				 * give the reserved back to others).
				 */
				mod_delayed_work(system_percpu_wq, &group->release_work,
					msecs_to_jiffies(TB_RELEASE_BW_TIMEOUT));
			}
		}

		ret = tb_tunnel_alloc_bandwidth(tunnel, requested_up,
						requested_down);
		if (ret)
			goto fail;

		return 0;
	}

	/*
	 * More bandwidth is requested. Release all the potential
	 * bandwidth from USB3 first.
	 */
	ret = tb_release_unused_usb3_bandwidth(tb, in, out);
	if (ret)
		goto fail;

	/*
	 * Then go over all tunnels that cross the same USB4 ports (they
	 * are also in the same group but we use the same function here
	 * that we use with the normal bandwidth allocation).
	 */
	ret = tb_available_bandwidth(tb, in, out, &available_up, &available_down,
				     true);
	if (ret)
		goto reclaim;

	tb_tunnel_dbg(tunnel, "bandwidth available for allocation %d/%d (+ %u reserved) Mb/s\n",
		      available_up, available_down, group->reserved);

	if ((*requested_up >= 0 &&
		available_up + group->reserved >= requested_up_corrected) ||
	    (*requested_down >= 0 &&
		available_down + group->reserved >= requested_down_corrected)) {
		int released = 0;

		/*
		 * If bandwidth on a link is >= asym_threshold
		 * transition the link to asymmetric.
		 */
		ret = tb_configure_asym(tb, in, out, *requested_up,
					*requested_down);
		if (ret) {
			tb_configure_sym(tb, in, out, true);
			goto fail;
		}

		ret = tb_tunnel_alloc_bandwidth(tunnel, requested_up,
						requested_down);
		if (ret) {
			tb_tunnel_warn(tunnel, "failed to allocate bandwidth\n");
			tb_configure_sym(tb, in, out, true);
		}

		if (downstream) {
			if (*requested_down > available_down)
				released = *requested_down - available_down;
		} else {
			if (*requested_up > available_up)
				released = *requested_up - available_up;
		}
		if (released) {
			group->reserved -= released;
			tb_dbg(tb, "group %d released %d total %d Mb/s\n",
			       group->index, released, group->reserved);
		}
	} else {
		ret = -ENOBUFS;
	}

reclaim:
	tb_reclaim_usb3_bandwidth(tb, in, out);
fail:
	if (ret && ret != -ENODEV) {
		/*
		 * Write back the same allocated (so no change), this
		 * makes the DPTX request fail on graphics side.
		 */
		tb_tunnel_dbg(tunnel,
			      "failing the request by rewriting allocated %d/%d Mb/s\n",
			      allocated_up, allocated_down);
		tb_tunnel_alloc_bandwidth(tunnel, &allocated_up, &allocated_down);
		tb_tunnel_event(tb, TB_TUNNEL_NO_BANDWIDTH, TB_TUNNEL_DP, in, out);
	}

	return ret;
}

static void tb_handle_dp_bandwidth_request(struct work_struct *work)
{
	struct tb_hotplug_event *ev = container_of(work, typeof(*ev), work.work);
	int requested_bw, requested_up, requested_down, ret;
	struct tb_tunnel *tunnel;
	struct tb *tb = ev->tb;
	struct tb_cm *tcm = tb_priv(tb);
	struct tb_switch *sw;
	struct tb_port *in;

	pm_runtime_get_sync(&tb->dev);

	mutex_lock(&tb->lock);
	if (!tcm->hotplug_active)
		goto unlock;

	sw = tb_switch_find_by_route(tb, ev->route);
	if (!sw) {
		tb_warn(tb, "bandwidth request from non-existent router %llx\n",
			ev->route);
		goto unlock;
	}

	in = &sw->ports[ev->port];
	if (!tb_port_is_dpin(in)) {
		tb_port_warn(in, "bandwidth request to non-DP IN adapter\n");
		goto put_sw;
	}

	tb_port_dbg(in, "handling bandwidth allocation request, retry %d\n", ev->retry);

	tunnel = tb_find_tunnel(tb, TB_TUNNEL_DP, in, NULL);
	if (!tunnel) {
		tb_port_warn(in, "failed to find tunnel\n");
		goto put_sw;
	}

	if (!usb4_dp_port_bandwidth_mode_enabled(in)) {
		if (tunnel->bw_mode) {
			/*
			 * Reset the tunnel back to use the legacy
			 * allocation.
			 */
			tunnel->bw_mode = false;
			tb_port_dbg(in, "DPTX disabled bandwidth allocation mode\n");
		} else {
			tb_port_warn(in, "bandwidth allocation mode not enabled\n");
		}
		goto put_sw;
	}

	ret = usb4_dp_port_requested_bandwidth(in);
	if (ret < 0) {
		if (ret == -ENODATA) {
			/*
			 * There is no request active so this means the
			 * BW allocation mode was enabled from graphics
			 * side. At this point we know that the graphics
			 * driver has read the DPRX capabilities so we
			 * can offer better bandwidth estimation.
			 */
			tb_port_dbg(in, "DPTX enabled bandwidth allocation mode, updating estimated bandwidth\n");
			tb_recalc_estimated_bandwidth(tb);
		} else {
			tb_port_warn(in, "failed to read requested bandwidth\n");
		}
		goto put_sw;
	}
	requested_bw = ret;

	tb_port_dbg(in, "requested bandwidth %d Mb/s\n", requested_bw);

	if (tb_tunnel_direction_downstream(tunnel)) {
		requested_up = -1;
		requested_down = requested_bw;
	} else {
		requested_up = requested_bw;
		requested_down = -1;
	}

	ret = tb_alloc_dp_bandwidth(tunnel, &requested_up, &requested_down);
	if (ret) {
		if (ret == -ENOBUFS) {
			tb_tunnel_warn(tunnel,
				       "not enough bandwidth available\n");
		} else if (ret == -ENOTCONN) {
			tb_tunnel_dbg(tunnel, "not active yet\n");
			/*
			 * We got bandwidth allocation request but the
			 * tunnel is not yet active. This means that
			 * tb_dp_tunnel_active() is not yet called for
			 * this tunnel. Allow it some time and retry
			 * this request a couple of times.
			 */
			if (ev->retry < TB_BW_ALLOC_RETRIES) {
				tb_tunnel_dbg(tunnel,
					      "retrying bandwidth allocation request\n");
				tb_queue_dp_bandwidth_request(tb, ev->route,
							      ev->port,
							      ev->retry + 1,
							      msecs_to_jiffies(50));
			} else {
				tb_tunnel_dbg(tunnel,
					      "run out of retries, failing the request");
			}
		} else {
			tb_tunnel_warn(tunnel,
				       "failed to change bandwidth allocation\n");
		}
	} else {
		tb_tunnel_dbg(tunnel,
			      "bandwidth allocation changed to %d/%d Mb/s\n",
			      requested_up, requested_down);

		/* Update other clients about the allocation change */
		tb_recalc_estimated_bandwidth(tb);
	}

put_sw:
	tb_switch_put(sw);
unlock:
	mutex_unlock(&tb->lock);

	pm_runtime_mark_last_busy(&tb->dev);
	pm_runtime_put_autosuspend(&tb->dev);

	kfree(ev);
}

static void tb_queue_dp_bandwidth_request(struct tb *tb, u64 route, u8 port,
					  int retry, unsigned long delay)
{
	struct tb_hotplug_event *ev;

	ev = kmalloc_obj(*ev);
	if (!ev)
		return;

	ev->tb = tb;
	ev->route = route;
	ev->port = port;
	ev->retry = retry;
	INIT_DELAYED_WORK(&ev->work, tb_handle_dp_bandwidth_request);
	queue_delayed_work(tb->wq, &ev->work, delay);
}

static void tb_handle_notification(struct tb *tb, u64 route,
				   const struct cfg_error_pkg *error)
{

	switch (error->error) {
	case TB_CFG_ERROR_PCIE_WAKE:
	case TB_CFG_ERROR_DP_CON_CHANGE:
	case TB_CFG_ERROR_DPTX_DISCOVERY:
		if (tb_cfg_ack_notification(tb->ctl, route, error))
			tb_warn(tb, "could not ack notification on %llx\n",
				route);
		break;

	case TB_CFG_ERROR_DP_BW:
		if (tb_cfg_ack_notification(tb->ctl, route, error))
			tb_warn(tb, "could not ack notification on %llx\n",
				route);
		tb_queue_dp_bandwidth_request(tb, route, error->port, 0, 0);
		break;

	default:
		/* Ignore for now */
		break;
	}
}

/*
 * tb_schedule_hotplug_handler() - callback function for the control channel
 *
 * Delegates to tb_handle_hotplug.
 */
static void tb_handle_event(struct tb *tb, enum tb_cfg_pkg_type type,
			    const void *buf, size_t size)
{
	const struct cfg_event_pkg *pkg = buf;
	u64 route = tb_cfg_get_route(&pkg->header);

	switch (type) {
	case TB_CFG_PKG_ERROR:
		tb_handle_notification(tb, route, (const struct cfg_error_pkg *)buf);
		return;
	case TB_CFG_PKG_EVENT:
		break;
	case TB_CFG_PKG_ICM_EVENT:
		if (tb_force_sw_cm) {
			struct tb_cm *tcm = tb_priv(tb);

			/*
			 * The resident ICM eats the physical hot edges and
			 * announces them in its own protocol, so the
			 * software CM never receives a native hot-plug
			 * packet on this host. Record the notification as a
			 * connect-request hint for the plug-directed retrain
			 * and pull the next reconcile pass forward so a
			 * healthy plug is detected promptly. A notification
			 * right after our own retrain edge is the firmware
			 * announcing that edge back to us: never arm it as
			 * a hint or every retrain seeds the next one.
			 */
			if (!time_before(jiffies, tcm->last_retrain_at +
					 msecs_to_jiffies(TB_PLUG_RETRAIN_SELF_MS)) ||
			    !tcm->last_retrain_at) {
				tcm->icm_hint = true;
				tcm->icm_hint_consumed = false;
				tcm->icm_hint_at = jiffies;
			}
			tb_dbg(tb,
			       "resident ICM event %#x: scheduling reconcile\n",
			       type);
			if (tcm->hotplug_active && port_reconcile_ms)
				mod_delayed_work(tb->wq, &tcm->reconcile_work,
						 msecs_to_jiffies(500));
			return;
		}
		fallthrough;
	default:
		tb_warn(tb, "unexpected event %#x, ignoring\n", type);
		return;
	}

	if (tb_cfg_ack_plug(tb->ctl, route, pkg->port, pkg->unplug)) {
		tb_warn(tb, "could not ack plug event on %llx:%x\n", route,
			pkg->port);
	}

	tb_queue_hotplug(tb, route, pkg->port, pkg->unplug);
}

static void tb_finalize_stopped_tunnels(struct tb *tb,
					struct list_head *tunnels,
					enum tb_domain_reset_state reset_state)
{
	struct tb_tunnel *tunnel;
	struct tb_tunnel *n;
	int ret;

	list_for_each_entry_safe(tunnel, n, tunnels, list) {
		if (!tb_tunnel_is_dma(tunnel)) {
			list_del_init(&tunnel->list);
			tb_tunnel_put_on_cm_stop(tunnel);
		} else if (reset_state == TB_DOMAIN_RESET_PROVEN) {
			list_del_init(&tunnel->list);
			tb_tunnel_put_after_revoke(tunnel);
		} else if (!tb_tunnel_release_safe(tunnel)) {
			tb_warn(tb,
				"retaining unresolved tunnel after unproven controller revocation\n");
		} else {
			list_del_init(&tunnel->list);
			ret = tb_tunnel_put(tunnel);
			WARN_ON(ret);
		}
	}
}

#if IS_ENABLED(CONFIG_USB4_KUNIT_TEST)
void tb_test_cm_finalize_stopped_tunnels(struct tb *tb,
					 struct list_head *tunnels,
					 bool controller_revoked)
{
	tb_finalize_stopped_tunnels(tb, tunnels,
				    controller_revoked ? TB_DOMAIN_RESET_PROVEN :
				    TB_DOMAIN_RESET_NONE);
}
#endif

static int tb_stop(struct tb *tb)
{
	struct tb_cm *tcm = tb_priv(tb);
	struct tb_tunnel *tunnel;
	struct tb_tunnel *n;
	struct tb_port *port;
	bool revoke_required = false;
	bool ctl_live;
	int ret;

	/*
	 * Everything below that touches config space is best-effort cleanup of
	 * hardware that is about to be re-initialised by the next driver load.
	 * When the control channel has stopped answering, those transactions
	 * cannot succeed -- and are not merely wasted. On appmana-019
	 * (2026-08-25 17:30:26) a live rmmod+modprobe ran while the software CM
	 * was already failing reads; tb_stop() pushed its teardown I/O into the
	 * unresponsive controller and the CIO went permanently mute (rx_total=0
	 * thereafter, surviving module reloads and warm reboots; only power
	 * removal clears it). So: ask first, and skip the hardware half of the
	 * teardown when nobody is listening. The software half (freeing tunnel
	 * objects, unregistering the switch) always runs.
	 */
	tb_ctl_enter_teardown(tb->ctl);
	ctl_live = tb_ctl_is_responsive(tb->ctl);
	if (!ctl_live)
		tb_warn(tb,
			"control channel unresponsive; skipping config space teardown to avoid hanging the controller\n");

	/*
	 * Close the re-arm gate FIRST, then cancel synchronously.
	 *
	 * The old order (cancel, then clear hotplug_active at the very end)
	 * left a window in which tb_handle_event() could re-arm reconcile_work
	 * with a 500 ms delay -- the control channel is still running here,
	 * tb_domain_remove() only stops it after cm_ops->stop() returns. A
	 * non-sync cancel_delayed_work() does not wait for a running instance
	 * either. flush_workqueue() in tb_domain_remove() does not wait on an
	 * armed timer, so the timer could fire after destroy_workqueue(tb->wq)
	 * and kfree(tb): __queue_work() on a destroyed workqueue with a freed
	 * tcm. Nothing in the tree sync-cancelled reconcile_work at all.
	 *
	 * The cancels stay NON-sync here on purpose: tb_stop() runs under
	 * tb->lock (tb_domain_remove()) and both work items take tb->lock, so
	 * a sync cancel here would be the appmana-008 inversion again. The
	 * synchronous sweep is in tb_deinit(), which tb_domain_remove() calls
	 * with the lock dropped.
	 */
	tcm->hotplug_active = false; /* signal tb_handle_hotplug to quit */
	cancel_delayed_work(&tcm->reconcile_work);
	cancel_delayed_work(&tcm->remove_work);
	/*
	 * A connector replug caught mid-hold must not strand the lanes
	 * disabled across a driver stop: the next start would read
	 * TB_PORT_DISABLED forever (deliberately-disabled ports are left
	 * alone by design).
	 */
	if (tb->root_switch) {
		tb_switch_for_each_port(tb->root_switch, port) {
			if (ctl_live && port->replug_phase == TB_REPLUG_HELD) {
				tb_port_enable(port);
				tb_port_enable(port->dual_link_port);
			}
			port->replug_phase = TB_REPLUG_IDLE;
		}
	}
	/*
	 * Quiesce every tunnel while its descriptor endpoints and the control
	 * channel still exist. A failed path remains owned; do not let the final
	 * reference silently return its HopIDs to an allocator.
	 */
	list_for_each_entry_safe(tunnel, n, &tcm->tunnel_list, list) {
		if (!tb_tunnel_is_dma(tunnel))
			continue;
		if (!ctl_live) {
			revoke_required = true;
			continue;
		}

		ret = tb_tunnel_deactivate(tunnel);
		if (ret)
			revoke_required = true;
	}
	if (tb_nhi_has_quarantined_rings(tb->nhi))
		revoke_required = true;

	return revoke_required ? -EUCLEAN : 0;
}

#if IS_ENABLED(CONFIG_USB4_KUNIT_TEST)
static void tb_mark_topology_unplugged(struct tb_switch *sw, bool revoked,
				       bool ownership_unresolved)
{
	struct tb_port *port;

	sw->is_unplugged = true;
	tb_switch_for_each_port(sw, port) {
		if (tb_port_has_remote(port)) {
			tb_mark_topology_unplugged(port->remote->sw, revoked,
						   ownership_unresolved);
		} else if (port->xdomain) {
			if (revoked)
				port->xdomain->path_teardown_err = 0;
			else if (ownership_unresolved &&
				 !port->xdomain->path_teardown_err)
				port->xdomain->path_teardown_err = -EUCLEAN;
			port->xdomain->is_unplugged = true;
		}
	}
}

void tb_test_cm_mark_topology_unplugged(struct tb_switch *sw, bool revoked,
					bool ownership_unresolved)
{
	tb_mark_topology_unplugged(sw, revoked, ownership_unresolved);
}
#endif

static void tb_finalize_stop(struct tb *tb,
			     enum tb_domain_reset_state reset_state,
			     bool ownership_unresolved)
{
	struct tb_cm *tcm = tb_priv(tb);

	tb_finalize_stopped_tunnels(tb, &tcm->tunnel_list, reset_state);
	tb_switch_remove(tb->root_switch);
	/*
	 * tb_switch_remove() ends in device_unregister() -> kfree(sw), and
	 * tb_remove_work() dereferences tb->root_switch with no
	 * hotplug_active guard (tb_free_unplugged_xdomains() is called
	 * unconditionally). Leaving the pointer dangling made an already
	 * queued tb_remove_work run against freed memory when
	 * tb_domain_remove()'s flush_workqueue() picked it up. icm_stop()
	 * has always nulled it here; the software CM never did.
	 */
	tb->root_switch = NULL;
}

static void tb_deinit(struct tb *tb)
{
	struct tb_cm *tcm = tb_priv(tb);
	struct tb_tunnel *tunnel;
	int i;

	/*
	 * Synchronous sweep of everything tb_stop() could only cancel
	 * non-synchronously (it runs under tb->lock and these take tb->lock).
	 * tb_domain_remove() calls tb_deinit() with the lock dropped, so this
	 * is the one place that can safely WAIT for them, and it must: an
	 * armed delayed_work timer survives flush_workqueue() and would fire
	 * after destroy_workqueue(tb->wq) and kfree(tb).
	 */
	cancel_delayed_work_sync(&tcm->reconcile_work);
	cancel_delayed_work_sync(&tcm->remove_work);
	list_for_each_entry(tunnel, &tcm->tunnel_list, list)
		tb_tunnel_drain_deferred(tunnel);

	/* Cancel all the release bandwidth workers */
	for (i = 0; i < ARRAY_SIZE(tcm->groups); i++)
		cancel_delayed_work_sync(&tcm->groups[i].release_work);
}

static int tb_scan_finalize_switch(struct device *dev, void *data)
{
	if (tb_is_switch(dev)) {
		struct tb_switch *sw = tb_to_switch(dev);

		/*
		 * If we found that the switch was already setup by the
		 * boot firmware, mark it as authorized now before we
		 * send uevent to userspace.
		 */
		if (sw->boot)
			sw->authorized = 1;

		dev_set_uevent_suppress(dev, false);
		kobject_uevent(&dev->kobj, KOBJ_ADD);
		device_for_each_child(dev, NULL, tb_scan_finalize_switch);
	}

	return 0;
}

static int tb_start(struct tb *tb, bool reset)
{
	struct tb_cm *tcm = tb_priv(tb);
	bool discover = true;
	struct tb_port *port;
	int ret;

	tb->root_switch = tb_switch_alloc(tb, &tb->dev, 0);
	if (IS_ERR(tb->root_switch))
		return PTR_ERR(tb->root_switch);

	/*
	 * ICM firmware upgrade needs running firmware and in native
	 * mode that is not available so disable firmware upgrade of the
	 * root switch.
	 *
	 * However, USB4 routers support NVM firmware upgrade if they
	 * implement the necessary router operations.
	 */
	tb->root_switch->no_nvm_upgrade = !tb_switch_is_usb4(tb->root_switch);
	/* All USB4 routers support runtime PM */
	tb->root_switch->rpm = tb_switch_is_usb4(tb->root_switch);

	ret = tb_switch_configure(tb->root_switch);
	if (ret) {
		tb_switch_put(tb->root_switch);
		return ret;
	}

	/* Announce the switch to the world */
	ret = tb_switch_add(tb->root_switch);
	if (ret) {
		tb_switch_put(tb->root_switch);
		return ret;
	}

	/*
	 * To support highest CLx state, we set host router's TMU to
	 * Normal mode.
	 */
	tb_switch_tmu_configure(tb->root_switch, TB_SWITCH_TMU_MODE_LOWRES);
	/* Enable TMU if it is off */
	tb_switch_tmu_enable(tb->root_switch);

	/*
	 * Boot firmware might have created tunnels of its own. Since we
	 * cannot be sure they are usable for us, tear them down and
	 * reset the ports to handle it as new hotplug for USB4 v1
	 * routers (for USB4 v2 and beyond we already do host reset).
	 */
	if (reset && tb_switch_is_usb4(tb->root_switch)) {
		discover = false;
		if (usb4_switch_version(tb->root_switch) == 1)
			tb_switch_reset(tb->root_switch);
	}

	if (discover) {
		/* Full scan to discover devices added before the driver was loaded. */
		tb_scan_switch(tb->root_switch);
		/* Find out tunnels created by the boot firmware */
		tb_discover_tunnels(tb);
		if (tb_tunnels_quarantined(tb))
			mod_delayed_work(tb->wq, &tcm->remove_work,
					 msecs_to_jiffies(1000));
		/* Add DP resources from the DP tunnels created by the boot firmware */
		tb_discover_dp_resources(tb);
	}

	/*
	 * If the boot firmware did not create USB 3.x tunnels create them
	 * now for the whole topology.
	 */
	tb_create_usb3_tunnels(tb->root_switch);
	/* Add DP IN resources for the root switch */
	tb_add_dp_resources(tb->root_switch);
	tb_switch_enter_redrive(tb->root_switch);
	/* Make the discovered switches available to the userspace */
	device_for_each_child(&tb->root_switch->dev, NULL,
			      tb_scan_finalize_switch);

	/* Allow tb_handle_hotplug to progress events */
	tcm->hotplug_active = true;

	/*
	 * A host-to-host link can train during the init window above -- after
	 * its port's initial scan, before hotplug was armed -- so its plug event
	 * was dropped (tb_handle_hotplug ignores events while !hotplug_active) and
	 * it is enumerated by neither path. Re-scan the root ports now that
	 * hotplug is armed to catch such a late link. Idempotent: a port that
	 * already has a remote switch or XDomain is skipped (port->remote /
	 * tb_xdomain_find_by_route), and a still-down port bails in
	 * tb_wait_for_port(). Without this a node permanently loses a neighbour
	 * whose peer booted slowly (appmana-009 never saw appmana-020).
	 */
	tb_scan_switch(tb->root_switch);

	/*
	 * A port whose peer is present but whose segment came up
	 * detection-wedged (both ends UNPLUGGED through warm reboots,
	 * 2026-07-10 019<->008) never generates a plug event at all. Re-arm
	 * detection on every still-unplugged root port once at start; a
	 * genuinely empty port re-arms harmlessly.
	 */
	tb_switch_for_each_port(tb->root_switch, port)
		if (tb_port_is_null(port) && !tb_is_upstream_port(port) &&
		    port->cap_phy)
			tb_port_kick_detection(port);

	/* Level-triggered fallback for lost hot events from here on. */
	if (port_reconcile_ms)
		queue_delayed_work(tb->wq, &tcm->reconcile_work,
				   msecs_to_jiffies(port_reconcile_ms));
	return 0;
}

static int tb_suspend_noirq(struct tb *tb)
{
	struct tb_cm *tcm = tb_priv(tb);
	int ret;

	tb_dbg(tb, "suspending...\n");
	ret = tb_disconnect_and_release_dp(tb);
	if (ret)
		return ret;
	tb_switch_exit_redrive(tb->root_switch);
	tb_switch_suspend(tb->root_switch, false);
	tcm->hotplug_active = false; /* signal tb_handle_hotplug to quit */
	cancel_delayed_work(&tcm->reconcile_work);
	tb_dbg(tb, "suspend finished\n");

	return 0;
}

static void tb_restore_children(struct tb_switch *sw)
{
	struct tb_port *port;

	/* No need to restore if the router is already unplugged */
	if (sw->is_unplugged)
		return;

	if (tb_enable_clx(sw))
		tb_sw_warn(sw, "failed to re-enable CL states\n");

	if (tb_enable_tmu(sw))
		tb_sw_warn(sw, "failed to restore TMU configuration\n");

	tb_switch_configuration_valid(sw);

	tb_switch_for_each_port(sw, port) {
		if (!tb_port_has_remote(port) && !port->xdomain)
			continue;

		if (port->remote) {
			tb_switch_set_link_width(port->remote->sw,
						 port->remote->sw->link_width);
			tb_switch_configure_link(port->remote->sw);

			tb_restore_children(port->remote->sw);
		} else if (port->xdomain) {
			tb_port_configure_xdomain(port, port->xdomain);
		}
	}
}

static void tb_free_unplugged_xdomains(struct tb_switch *sw)
{
	struct tb_port *port;

	tb_switch_for_each_port(sw, port) {
		if (tb_is_upstream_port(port))
			continue;
		if (port->xdomain && port->xdomain->is_unplugged) {
			tb_retimer_remove_all(port);
			tb_xdomain_remove(port->xdomain);
			tb_port_unconfigure_xdomain(port);
			port->xdomain = NULL;
		} else if (port->remote) {
			tb_free_unplugged_xdomains(port->remote->sw);
		}
	}
}

struct tb_resume_activation_ops {
	void (*schedule_cleanup)(struct tb *tb, void *data);
};

static void tb_resume_schedule_cleanup(struct tb *tb, void *data)
{
	struct tb_cm *tcm = tb_priv(tb);

	mod_delayed_work(tb->wq, &tcm->remove_work, msecs_to_jiffies(1000));
}

static const struct tb_resume_activation_ops tb_resume_activation_ops = {
	.schedule_cleanup = tb_resume_schedule_cleanup,
};

static int __tb_resume_activate_tunnels(struct tb *tb,
					struct list_head *tunnels,
					unsigned int usb3_delay,
					const struct tb_resume_activation_ops *ops,
					void *data)
{
	struct tb_tunnel *tunnel, *n;
	bool cleanup_required = false;
	int res, ret;

	list_for_each_entry_safe(tunnel, n, tunnels, list) {
		if (usb3_delay && tb_tunnel_is_usb3(tunnel)) {
			msleep(usb3_delay);
			usb3_delay = 0;
		}
		ret = tb_tunnel_activate(tunnel);
		if (ret && ret != -EINPROGRESS)
			goto rollback;
	}

	return 0;

rollback:
	/*
	 * Tunnel activation is one resume transaction. A later failure must not
	 * leave an earlier prefix passing traffic against a partially restored
	 * topology. The failing tunnel has already attempted its own rollback;
	 * preserve that quarantine and unwind every earlier activation even if
	 * one of those deactivations also fails.
	 */
	if (tunnel->cleanup_only ||
	    tunnel->state == TB_TUNNEL_TEARDOWN_FAILED)
		cleanup_required = true;
	list_for_each_entry_continue_reverse(tunnel, tunnels, list) {
		res = tb_tunnel_deactivate(tunnel);
		if (res)
			cleanup_required = true;
	}

	if (cleanup_required) {
		ops->schedule_cleanup(tb, data);
		return -EUCLEAN;
	}

	return ret;
}

#if IS_ENABLED(CONFIG_USB4_KUNIT_TEST)
int tb_test_resume_activate_tunnels(struct tb *tb, struct list_head *tunnels,
				    unsigned int usb3_delay,
				    void (*schedule_cleanup)(struct tb *tb,
							     void *data),
				    void *data)
{
	const struct tb_resume_activation_ops ops = {
		.schedule_cleanup = schedule_cleanup,
	};

	return __tb_resume_activate_tunnels(tb, tunnels, usb3_delay, &ops, data);
}
#endif

static int tb_resume_noirq(struct tb *tb)
{
	struct tb_cm *tcm = tb_priv(tb);
	struct tb_tunnel *tunnel, *n;
	unsigned int usb3_delay = 0;
	LIST_HEAD(tunnels);
	int res, ret = 0;

	tb_dbg(tb, "resuming...\n");

	/*
	 * For non-USB4 hosts (Apple systems) remove any PCIe devices
	 * the firmware might have setup.
	 */
	if (!tb_switch_is_usb4(tb->root_switch))
		tb_switch_reset(tb->root_switch);

	tb_switch_resume(tb->root_switch, false);
	ret = tb_free_invalid_tunnels(tb);
	if (ret) {
		tb_resume_schedule_cleanup(tb, NULL);
		return ret;
	}
	tb_free_unplugged_children(tb->root_switch);
	tb_free_unplugged_xdomains(tb->root_switch);
	tb_restore_children(tb->root_switch);

	/*
	 * If we get here from suspend to disk the boot firmware or the
	 * restore kernel might have created tunnels of its own. Since
	 * we cannot be sure they are usable for us we find and tear
	 * them down.
	 */
	tb_switch_discover_tunnels(tb->root_switch, &tunnels, false);
	list_for_each_entry_safe_reverse(tunnel, n, &tunnels, list) {
		if (tb_tunnel_is_usb3(tunnel))
			usb3_delay = 500;
		tunnel->cleanup_only = true;
		res = tb_tunnel_deactivate(tunnel);
		if (res) {
			list_move_tail(&tunnel->list, &tcm->tunnel_list);
			if (!ret)
				ret = res;
			continue;
		}
		list_del_init(&tunnel->list);
		WARN_ON(tb_tunnel_put(tunnel));
	}
	if (ret) {
		tb_resume_schedule_cleanup(tb, NULL);
		return ret;
	}
	if (tb_tunnels_quarantined(tb)) {
		tb_resume_schedule_cleanup(tb, NULL);
		return -EUCLEAN;
	}

	/* Re-create our tunnels now */
	ret = __tb_resume_activate_tunnels(tb, &tcm->tunnel_list, usb3_delay,
					   &tb_resume_activation_ops, NULL);
	if (ret)
		return ret;
	if (!list_empty(&tcm->tunnel_list)) {
		/*
		 * the pcie links need some time to get going.
		 * 100ms works for me...
		 */
		tb_dbg(tb, "tunnels restarted, sleeping for 100ms\n");
		msleep(100);
	}
	tb_switch_enter_redrive(tb->root_switch);
	 /* Allow tb_handle_hotplug to progress events */
	tcm->hotplug_active = true;
	if (port_reconcile_ms)
		queue_delayed_work(tb->wq, &tcm->reconcile_work,
				   msecs_to_jiffies(port_reconcile_ms));
	tb_dbg(tb, "resume finished\n");

	return 0;
}

static int tb_freeze_noirq(struct tb *tb)
{
	struct tb_cm *tcm = tb_priv(tb);

	tcm->hotplug_active = false;
	return 0;
}

static int tb_thaw_noirq(struct tb *tb)
{
	struct tb_cm *tcm = tb_priv(tb);

	tcm->hotplug_active = true;
	return 0;
}

static void tb_complete(struct tb *tb)
{
	/*
	 * Unregister unplugged XDomains and if there is a case where
	 * another domain is swapped in place of unplugged XDomain we
	 * need to run another rescan.
	 */
	if (tb_domain_unregister_unplugged_xdomains(tb)) {
		scoped_guard(mutex, &tb->lock)
			tb_scan_switch(tb->root_switch);
	}
}

static int tb_runtime_suspend(struct tb *tb)
{
	struct tb_cm *tcm = tb_priv(tb);
	int ret;

	mutex_lock(&tb->lock);
	/*
	 * The below call only releases DP resources to allow exiting and
	 * re-entering redrive mode.
	 */
	ret = tb_disconnect_and_release_dp(tb);
	if (ret) {
		mutex_unlock(&tb->lock);
		return ret;
	}
	tb_switch_exit_redrive(tb->root_switch);
	tb_switch_suspend(tb->root_switch, true);
	tcm->hotplug_active = false;
	cancel_delayed_work(&tcm->reconcile_work);
	mutex_unlock(&tb->lock);

	return 0;
}

static void tb_remove_work(struct work_struct *work)
{
	struct tb_cm *tcm = container_of(work, struct tb_cm, remove_work.work);
	struct tb *tb = tcm_to_tb(tcm);
	int ret = 0;

	mutex_lock(&tb->lock);
	if (tb->root_switch) {
		ret = tb_retry_quarantined_tunnels(tb);
		if (!ret)
			ret = tb_free_invalid_tunnels(tb);
		if (!ret) {
			tb_free_unplugged_children(tb->root_switch);
			tb_free_unplugged_xdomains(tb->root_switch);
		}
	}
	mutex_unlock(&tb->lock);
	if (ret)
		mod_delayed_work(tb->wq, &tcm->remove_work,
				 msecs_to_jiffies(1000));

	/* Service-driver unbind callbacks must run without the domain lock. */
	tb_domain_unregister_unplugged_xdomains(tb);
}

static int tb_runtime_resume(struct tb *tb)
{
	struct tb_cm *tcm = tb_priv(tb);
	int ret;

	mutex_lock(&tb->lock);
	tb_switch_resume(tb->root_switch, true);
	ret = tb_free_invalid_tunnels(tb);
	if (ret) {
		tb_resume_schedule_cleanup(tb, NULL);
		goto err_unlock;
	}
	if (tb_tunnels_quarantined(tb)) {
		tb_resume_schedule_cleanup(tb, NULL);
		ret = -EUCLEAN;
		goto err_unlock;
	}
	tb_restore_children(tb->root_switch);
	ret = __tb_resume_activate_tunnels(tb, &tcm->tunnel_list, 0,
					   &tb_resume_activation_ops, NULL);
	if (ret)
		goto err_unlock;
	tb_switch_enter_redrive(tb->root_switch);
	tcm->hotplug_active = true;
	if (port_reconcile_ms)
		queue_delayed_work(tb->wq, &tcm->reconcile_work,
				   msecs_to_jiffies(port_reconcile_ms));
	mutex_unlock(&tb->lock);

	/*
	 * Schedule cleanup of any unplugged devices. Run this in a
	 * separate thread to avoid possible deadlock if the device
	 * removal runtime resumes the unplugged device.
	 */
	queue_delayed_work(tb->wq, &tcm->remove_work, msecs_to_jiffies(50));
	return 0;

err_unlock:
	mutex_unlock(&tb->lock);
	return ret;
}

/*
 * Only does anything under force_sw_cm: a resident (broken) ICM serves
 * config space only after it has seen DRIVER_READY, so send it before
 * tb_start() reads the root switch. Without this the first read times
 * out and the whole NHI probe fails with -ETIMEDOUT.
 */
static int tb_driver_ready(struct tb *tb)
{
	if (!tb_force_sw_cm)
		return 0;
	return icm_unlock_config_space(tb);
}

static const struct tb_cm_ops tb_cm_ops = {
	.driver_ready = tb_driver_ready,
	.start = tb_start,
	.stop = tb_stop,
	.finalize_stop = tb_finalize_stop,
	.deinit = tb_deinit,
	.suspend_noirq = tb_suspend_noirq,
	.resume_noirq = tb_resume_noirq,
	.freeze_noirq = tb_freeze_noirq,
	.thaw_noirq = tb_thaw_noirq,
	.complete = tb_complete,
	.runtime_suspend = tb_runtime_suspend,
	.runtime_resume = tb_runtime_resume,
	.handle_event = tb_handle_event,
	.disapprove_switch = tb_disconnect_pci,
	.approve_switch = tb_tunnel_pci,
	.approve_xdomain_paths = tb_approve_xdomain_paths,
	.disconnect_xdomain_paths = tb_disconnect_xdomain_paths,
	.retry_xdomain_paths = tb_retry_xdomain_paths,
	.xdomain_paths_active = tb_check_xdomain_paths_active,
};

/*
 * During suspend the Thunderbolt controller is reset and all PCIe
 * tunnels are lost. The NHI driver will try to reestablish all tunnels
 * during resume. This adds device links between the tunneled PCIe
 * downstream ports and the NHI so that the device core will make sure
 * NHI is resumed first before the rest.
 */
static bool tb_apple_add_links(struct tb_nhi *nhi)
{
	struct pci_dev *upstream, *pdev;
	bool ret;

	if (!x86_apple_machine)
		return false;

	switch (nhi->pdev->device) {
	case PCI_DEVICE_ID_INTEL_LIGHT_RIDGE:
	case PCI_DEVICE_ID_INTEL_CACTUS_RIDGE_4C:
	case PCI_DEVICE_ID_INTEL_FALCON_RIDGE_2C_NHI:
	case PCI_DEVICE_ID_INTEL_FALCON_RIDGE_4C_NHI:
		break;
	default:
		return false;
	}

	upstream = pci_upstream_bridge(nhi->pdev);
	while (upstream) {
		if (!pci_is_pcie(upstream))
			return false;
		if (pci_pcie_type(upstream) == PCI_EXP_TYPE_UPSTREAM)
			break;
		upstream = pci_upstream_bridge(upstream);
	}

	if (!upstream)
		return false;

	/*
	 * For each hotplug downstream port, create add device link
	 * back to NHI so that PCIe tunnels can be re-established after
	 * sleep.
	 */
	ret = false;
	for_each_pci_bridge(pdev, upstream->subordinate) {
		const struct device_link *link;

		if (!pci_is_pcie(pdev))
			continue;
		if (pci_pcie_type(pdev) != PCI_EXP_TYPE_DOWNSTREAM ||
		    !pdev->is_pciehp)
			continue;

		link = device_link_add(&pdev->dev, &nhi->pdev->dev,
				       DL_FLAG_AUTOREMOVE_SUPPLIER |
				       DL_FLAG_PM_RUNTIME);
		if (link) {
			dev_dbg(&nhi->pdev->dev, "created link from %s\n",
				dev_name(&pdev->dev));
			ret = true;
		} else {
			dev_warn(&nhi->pdev->dev, "device link creation from %s failed\n",
				 dev_name(&pdev->dev));
		}
	}

	return ret;
}

struct tb *tb_probe(struct tb_nhi *nhi)
{
	struct tb_cm *tcm;
	struct tb *tb;

	tb = tb_domain_alloc(nhi, TB_TIMEOUT, sizeof(*tcm));
	if (!tb)
		return NULL;

	if (tb_acpi_may_tunnel_pcie())
		tb->security_level = TB_SECURITY_USER;
	else
		tb->security_level = TB_SECURITY_NOPCIE;

	tb->cm_ops = &tb_cm_ops;

	tcm = tb_priv(tb);
	INIT_LIST_HEAD(&tcm->tunnel_list);
	INIT_LIST_HEAD(&tcm->dp_resources);
	INIT_DELAYED_WORK(&tcm->remove_work, tb_remove_work);
	INIT_DELAYED_WORK(&tcm->reconcile_work, tb_reconcile_work);
	tb_init_bandwidth_groups(tcm);

	tb_dbg(tb, "using software connection manager\n");

	/*
	 * Device links are needed to make sure we establish tunnels
	 * before the PCIe/USB stack is resumed so complain here if we
	 * found them missing.
	 */
	if (!tb_apple_add_links(nhi) && !tb_acpi_add_links(nhi))
		tb_warn(tb, "device links to tunneled native ports are missing!\n");

	return tb;
}
