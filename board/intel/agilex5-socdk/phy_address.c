// SPDX-License-Identifier: GPL-2.0+
/*
 * The DE25-Nano's Ethernet PHY, a KSZ9031, takes its MDIO address from strap pins as it
 * comes out of reset. Bit 0 of the address is read from its LED1 pin, which also drives
 * the yellow LED of the RJ45 socket, and on some resets that pin reads low: the PHY then
 * answers at address 0 instead of 1, sometimes for many resets in a row, and works
 * normally there. Linux, told address 1, finds no PHY and has no network.
 *
 * So, before Linux starts: if nothing answers at the address Linux's device tree gives
 * the PHY of ethernet0, and exactly one PHY answers at another address on that MAC's MDIO
 * bus, give Linux that address instead. The node keeps its name, so that overlays that
 * name it by its path still apply.
 *
 * The KSZ9031 has three address strap pins, PHYAD[2:0], and its two upper address bits are
 * always 0, so only addresses 0 to 7 are looked at. A read that fails ends the search, and
 * Linux's tree is left as it is.
 */
#include <dm.h>
#include <fdt_support.h>
#include <miiphy.h>
#include <net.h>
#include <linux/libfdt.h>

#define PHY_MAX_STRAP_ADDR	7

/* 1: a PHY answers at addr; 0: none; negative: the read failed. */
static int phy_answers(struct mii_dev *bus, int addr)
{
	int hi, lo;
	u32 id;

	hi = bus->read(bus, addr, MDIO_DEVAD_NONE, MII_PHYSID1);
	if (hi < 0)
		return hi;
	lo = bus->read(bus, addr, MDIO_DEVAD_NONE, MII_PHYSID2);
	if (lo < 0)
		return lo;
	/* As Linux and U-Boot judge an ID: nothing there reads as ones in its low 29 bits. */
	id = ((u32)hi & 0xffff) << 16 | (lo & 0xffff);
	return id && (id & 0x1fffffff) != 0x1fffffff;
}

int ft_system_setup(void *blob, struct bd_info *bd)
{
	const fdt32_t *handle, *reg;
	struct udevice *dev;
	struct mii_dev *bus;
	int mac, node, len, addr, ret, found = -1, count = 0;
	u32 want;

	mac = fdt_path_offset(blob, "ethernet0");
	if (mac < 0)
		return 0;
	handle = fdt_getprop(blob, mac, "phy-handle", &len);
	if (!handle || len != sizeof(*handle))
		return 0;
	node = fdt_node_offset_by_phandle(blob, fdt32_to_cpu(*handle));
	if (node < 0)
		return 0;
	/* The PHY must be on this MAC's own MDIO bus, the one searched below. */
	if (fdt_parent_offset(blob, fdt_parent_offset(blob, node)) != mac)
		return 0;
	reg = fdt_getprop(blob, node, "reg", &len);
	if (!reg || len != sizeof(*reg))
		return 0;
	want = fdt32_to_cpu(*reg);
	if (want > PHY_MAX_STRAP_ADDR)
		return 0;

	/* Probing U-Boot's ethernet0 registers its MDIO bus. Is it the same MAC? */
	if (uclass_get_device_by_seq(UCLASS_ETH, 0, &dev))
		return 0;
	reg = fdt_getprop(blob, mac, "reg", NULL);
	if (!reg || fdt_translate_address(blob, mac, reg) != dev_read_addr(dev))
		return 0;
	bus = miiphy_get_dev_by_name(dev->name);
	if (!bus)
		return 0;
	ret = phy_answers(bus, want);
	if (ret)
		goto done;

	for (addr = 0; addr <= PHY_MAX_STRAP_ADDR; addr++) {
		if (addr == want)
			continue;
		ret = phy_answers(bus, addr);
		if (ret < 0)
			goto done;
		if (ret) {
			found = addr;
			count++;
		}
	}
	if (count != 1) {
		printf("Ethernet PHY: nothing answers at MDIO address %u, %s\n", want,
		       count ? "and more than one PHY answers elsewhere" :
		       "nor at any other from 0 to 7");
		return 0;
	}
	if (fdt_setprop_u32(blob, node, "reg", found)) {
		printf("Ethernet PHY: answers at MDIO address %d, not %u, and Linux could not be told\n",
		       found, want);
		return 0;
	}
	printf("Ethernet PHY: answers at MDIO address %d, not %u: Linux is told %d\n",
	       found, want, found);
	return 0;
done:
	if (ret < 0)
		printf("Ethernet PHY: MDIO read failed (%d), leaving the address unchanged\n", ret);
	return 0;
}
