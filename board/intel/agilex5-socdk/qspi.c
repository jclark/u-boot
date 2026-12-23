// SPDX-License-Identifier: GPL-2.0+
/* DE25-Nano QSPI handoff from the Secure Device Manager. */
#include <fdt_support.h>
#include <spi_flash.h>
#include <asm/arch/clock_manager.h>
#include <linux/libfdt.h>

static int enable_qspi(void *blob, u32 hz)
{
	const fdt32_t *clocks;
	int node, clk, len, ret;

	node = fdt_node_offset_by_compatible(blob, -1, "cdns,qspi-nor");
	if (node < 0)
		return 0;
	/* Without a flash in the OS tree, its driver would only fail to probe. */
	if (fdt_first_subnode(blob, node) < 0)
		return 0;
	clocks = fdt_getprop(blob, node, "clocks", &len);
	if (!clocks || len != sizeof(*clocks))
		return 0;
	clk = fdt_node_offset_by_phandle(blob, fdt32_to_cpu(*clocks));
	if (clk < 0 || fdt_node_check_compatible(blob, clk, "fixed-clock"))
		return 0;
	ret = fdt_setprop_inplace_u32(blob, clk, "clock-frequency", hz);
	if (ret)
		return ret;

	return fdt_status_okay(blob, node);
}

/* Keep the OS tree disabled unless the flash also answers a probe. */
int ft_board_setup(void *blob, struct bd_info *bd)
{
	u32 hz = cm_get_qspi_controller_clk_hz();
	struct udevice *flash;

	if (!hz || spi_flash_probe_bus_cs(0, 0, &flash))
		return 0;

	/* An error here would stop the boot, and the flash is not needed for it. */
	if (enable_qspi(blob, hz))
		printf("QSPI: could not update the OS device tree\n");

	return 0;
}
