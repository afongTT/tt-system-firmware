/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "harvesting.h"
#include "noc.h"
#include "noc2axi.h"
#include "noc_init.h"
#include "reg_mock.h"

/* NIU config registers, as word offsets from NIU register base + 0x100. */
#define NIU_CFG_BASE              0x100
#define NIU_CFG_0                 0x0
#define NOC_X_ID_TRANSLATE_TABLE  0x6
#define NOC_Y_ID_TRANSLATE_TABLE  0xC
#define NOC_ID_LOGICAL            0x12
#define NOC_ID_TRANSLATE_COL_MASK 0x14
#define NOC_ID_TRANSLATE_ROW_MASK 0x15
#define NUM_NIU_CFG_REGS          0x16

#define NIU_CFG_0_NOC_ID_TRANSLATE_EN 14

#define TRANSLATE_ID_WIDTH      5
#define TRANSLATE_IDS_PER_REG   6
#define TRANSLATE_TABLE_ENTRIES 32

#define NUM_TLBS 16

#define ARC_NOC0_X 8
#define PCIE0_X    2 /* NOC 0 X of the PCIe instance 0 endpoint */

/* Where each NOC2AXI TLB points, in that NOC's untranslated coordinates. */
static struct {
	uint8_t x;
	uint8_t y;
	uint32_t base;
} tlbs[NUM_NOCS][NUM_TLBS];

/* NIU config registers of every node, indexed by that NOC's untranslated coordinates. */
static uint32_t niu_cfg[NUM_NOCS][NOC_X_SIZE][NOC_Y_SIZE][NUM_NIU_CFG_REGS];

static uint16_t boot_eth_enabled;

void __real_NOC2AXITlbSetup(const uint8_t ring, const uint8_t tlb_num, const uint8_t x,
			    const uint8_t y, const uint64_t addr);

/* Linked with --wrap: WriteReg only sees the TLB window address, so this is the only way to know
 * which node a write goes to.
 */
void __wrap_NOC2AXITlbSetup(const uint8_t ring, const uint8_t tlb_num, const uint8_t x,
			    const uint8_t y, const uint64_t addr)
{
	tlbs[ring][tlb_num].x = x;
	tlbs[ring][tlb_num].y = y;
	tlbs[ring][tlb_num].base = addr & NOC_TLB_WINDOW_ADDR_MASK;

	__real_NOC2AXITlbSetup(ring, tlb_num, x, y, addr);
}

static void write_reg_niu_cfg(uint32_t addr, uint32_t val)
{
	if (addr < ARC_NOC0_BASE_ADDR) {
		return; /* Not through a NOC TLB. */
	}

	uint8_t noc_id = (addr >= ARC_NOC1_BASE_ADDR) ? 1 : 0;
	uint8_t tlb_num = (addr >> NOC_TLB_LOG_SIZE) % NUM_TLBS;
	uint8_t x = tlbs[noc_id][tlb_num].x;
	uint8_t y = tlbs[noc_id][tlb_num].y;
	uint32_t reg =
		((addr & NOC_TLB_WINDOW_ADDR_MASK) - tlbs[noc_id][tlb_num].base - NIU_CFG_BASE) /
		sizeof(uint32_t);

	zassert_true(x < NOC_X_SIZE && y < NOC_Y_SIZE, "write to NOC %u %u-%u", noc_id, x, y);

	if (reg < NUM_NIU_CFG_REGS) {
		niu_cfg[noc_id][x][y][reg] = val;
	}
}

static uint8_t table_lookup(const uint32_t *table, uint8_t id)
{
	return (table[id / TRANSLATE_IDS_PER_REG] >>
		(id % TRANSLATE_IDS_PER_REG * TRANSLATE_ID_WIDTH)) &
	       BIT_MASK(TRANSLATE_ID_WIDTH);
}

/* Whether a node, given in NOC 0 coordinates, needs a logical ID that works on both NOCs. */
static bool needs_logical_id(uint8_t noc0_x, uint8_t noc0_y)
{
	uint8_t px = NocToPhysX(noc0_x, 0);
	bool gddr = (px == 0 || px == NOC_X_SIZE - 1);

	if (noc0_y == 0) {
		/* SERDES and the unused PCIe instance have no translated coordinates. */
		return gddr || noc0_x == ARC_NOC0_X || noc0_x == PCIE0_X;
	}
	if (noc0_y == 1 && px >= 1 && px <= NUM_TENSIX_X) {
		/* Neither do disabled ETH. */
		return IS_BIT_SET(tile_enable.eth_enabled, px - 1);
	}
	return true;
}

/* Translate each node's NOC_ID_LOGICAL the way the NIU would, and check that it leads back to the
 * same node.
 */
static void check_logical_ids(uint16_t bad_tensix_cols)
{
	for (uint8_t noc_id = 0; noc_id < NUM_NOCS; noc_id++) {
		for (uint8_t noc0_x = 0; noc0_x < NOC_X_SIZE; noc0_x++) {
			for (uint8_t noc0_y = 0; noc0_y < NOC_Y_SIZE; noc0_y++) {
				if (!needs_logical_id(noc0_x, noc0_y)) {
					continue;
				}

				uint8_t x = noc_id ? NOC0_X_TO_NOC1(noc0_x) : noc0_x;
				uint8_t y = noc_id ? NOC0_Y_TO_NOC1(noc0_y) : noc0_y;
				const uint32_t *cfg = niu_cfg[noc_id][x][y];

				zassert_true(
					IS_BIT_SET(cfg[NIU_CFG_0], NIU_CFG_0_NOC_ID_TRANSLATE_EN),
					"NOC %u %u-%u: translation off", noc_id, x, y);

				uint8_t logical_x = cfg[NOC_ID_LOGICAL] & BIT_MASK(6);
				uint8_t logical_y = (cfg[NOC_ID_LOGICAL] >> 6) & BIT_MASK(6);

				zassert_true(logical_x < TRANSLATE_TABLE_ENTRIES &&
						     logical_y < TRANSLATE_TABLE_ENTRIES,
					     "NOC %u %u-%u: logical ID %u-%u", noc_id, x, y,
					     logical_x, logical_y);

				uint8_t to_x = logical_x;
				uint8_t to_y = logical_y;

				if (!IS_BIT_SET(cfg[NOC_ID_TRANSLATE_ROW_MASK], logical_y)) {
					to_x = table_lookup(&cfg[NOC_X_ID_TRANSLATE_TABLE],
							    logical_x);
				}
				if (!IS_BIT_SET(cfg[NOC_ID_TRANSLATE_COL_MASK], logical_x)) {
					to_y = table_lookup(&cfg[NOC_Y_ID_TRANSLATE_TABLE],
							    logical_y);
				}

				zassert_true(to_x == x && to_y == y,
					     "bad tensix %04x, eth enabled %04x: NOC %u %u-%u has "
					     "logical ID %u-%u, which goes to %u-%u",
					     bad_tensix_cols, tile_enable.eth_enabled, noc_id, x, y,
					     logical_x, logical_y, to_x, to_y);
			}
		}
	}
}

/* Every combination of:
 * - 0, 1 or 2 harvested Tensix columns
 * - none or one of ETH 4-6 harvested
 * - none or one of ETH 7-9 harvested
 */
ZTEST(noc_translation, test_logical_ids)
{
	/* skip is what InitNocTranslationFromHarvesting picks for each case. */
	static const struct {
		uint16_t disabled;
		uint16_t skip;
	} kEth456[] = {{0, BIT(5)}, {BIT(4), BIT(4)}, {BIT(5), BIT(5)}, {BIT(6), BIT(6)}},
	  kEth789[] = {{0, BIT(8)}, {BIT(7), BIT(7)}, {BIT(8), BIT(8)}, {BIT(9), BIT(9)}};
	unsigned int num_cases = 0;

	WriteReg_fake.custom_fake = write_reg_niu_cfg;

	for (uint32_t bad_cols = 0; bad_cols < BIT(NUM_TENSIX_X); bad_cols++) {
		if (__builtin_popcount(bad_cols) > 2) {
			continue;
		}

		ARRAY_FOR_EACH_PTR(kEth456, eth456) {
			ARRAY_FOR_EACH_PTR(kEth789, eth789) {
				tile_enable.eth_enabled = BIT_MASK(NUM_TENSIX_X) &
							  ~(eth456->disabled | eth789->disabled);
				memset(niu_cfg, 0, sizeof(niu_cfg));

				InitNocTranslation(0, bad_cols, NO_BAD_GDDR,
						   eth456->skip | eth789->skip);
				check_logical_ids(bad_cols);
				num_cases++;
			}
		}
	}

	zassert_equal(num_cases, 106 * 4 * 4);
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	boot_eth_enabled = tile_enable.eth_enabled;
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	tile_enable.eth_enabled = boot_eth_enabled;
	ClearNocTranslation();
}

ZTEST_SUITE(noc_translation, NULL, NULL, before, after, NULL);
