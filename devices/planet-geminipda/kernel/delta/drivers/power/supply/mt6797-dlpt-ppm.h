/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Power budget -> per-cluster OPP limits, the way the vendor PPM does it on
 * MT6797 (gemian 3.18 ppm_v1/src/mt_ppm_main.c ppm_main_update_req_by_pwr(),
 * PPM_USE_EFFICIENCY_TABLE; SB tables from mt_ppm_efficiency_table.h).
 *
 * Start from the OPPs in use now. With budget left, raise the limit of the
 * cluster that gains most per mW; over budget, lower the one that loses
 * least. So an idle cluster's share goes to the one that needs it.
 * Only integers in, integers out: also built in user space for testing.
 */
static const int efficiency_b_sb[3][8] = {
	{0, 0, 0, 0, 0, 0, 0},
	{50, 48, 77, 56, 56, 126, 156, 1150},
	{56, 54, 86, 63, 64, 140, 174, 1700}
};

static const int efficiency_lxll_sb[5][5][8] = {
	{
		{0, 0, 0, 0, 0, 0, 0},
		{68, 80, 110, 131, 190, 128, 237, 1820},
		{85, 101, 138, 164, 235, 164, 298, 3630},
		{93, 111, 150, 179, 256, 181, 326, 3630},
		{98, 116, 158, 188, 268, 190, 341, 3630}
	},
	{
		{57, 67, 86, 101, 150, 114, 183, 1660},
		{61, 72, 95, 112, 164, 119, 203, 1660},
		{70, 83, 111, 131, 190, 138, 238, 1660},
		{77, 91, 122, 145, 208, 151, 263, 1660},
		{82, 97, 130, 155, 222, 160, 281, 1660}
	},
	{
		{68, 79, 103, 120, 176, 137, 217, 2700},
		{68, 79, 104, 123, 180, 135, 222, 2700},
		{74, 87, 115, 135, 197, 146, 246, 2700},
		{78, 93, 123, 145, 210, 155, 264, 2700},
		{82, 97, 129, 153, 220, 163, 278, 2700}
	},
	{
		{72, 84, 109, 128, 188, 147, 232, 2700},
		{71, 84, 109, 128, 188, 143, 233, 2700},
		{76, 89, 117, 138, 201, 152, 251, 2700},
		{79, 94, 124, 146, 211, 158, 265, 2700},
		{82, 97, 129, 152, 219, 164, 277, 2700}
	},
	{
		{75, 87, 113, 132, 194, 152, 240, 2700},
		{74, 86, 113, 132, 193, 148, 240, 2700},
		{77, 91, 119, 140, 203, 155, 254, 2700},
		{80, 94, 124, 146, 211, 160, 265, 2700},
		{83, 97, 128, 151, 219, 165, 275, 2700}
	}
};

static const int delta_power_b_sb[3][8] = {
	{0, 0, 0, 0, 0, 0, 0},
	{331, 323, 428, 258, 165, 237, 251, 348},
	{589, 572, 766, 454, 290, 425, 450, 235}
};

static const int delta_power_lxll_sb[5][5][8] = {
	{
		{0, 0, 0, 0, 0, 0, 0},
		{99, 90, 82, 39, 41, 30, 52, 80},
		{158, 143, 130, 61, 66, 48, 83, 40},
		{216, 197, 178, 84, 92, 65, 113, 40},
		{274, 250, 227, 107, 117, 82, 144, 40}
	},
	{
		{177, 160, 142, 67, 75, 54, 89, 128},
		{276, 250, 224, 105, 116, 84, 141, 128},
		{334, 303, 273, 128, 141, 101, 171, 128},
		{393, 356, 321, 151, 166, 119, 202, 128},
		{451, 409, 369, 174, 192, 136, 233, 128}
	},
	{
		{297, 268, 240, 112, 127, 90, 149, 79},
		{397, 359, 322, 151, 168, 120, 201, 79},
		{455, 412, 370, 173, 193, 137, 232, 79},
		{513, 465, 418, 196, 218, 155, 263, 79},
		{571, 518, 467, 219, 244, 172, 293, 79}
	},
	{
		{418, 377, 337, 158, 179, 126, 210, 79},
		{517, 468, 419, 196, 220, 156, 261, 79},
		{575, 521, 467, 219, 245, 173, 292, 79},
		{634, 574, 516, 242, 271, 191, 323, 79},
		{692, 627, 564, 265, 296, 208, 354, 79}
	},
	{
		{539, 486, 435, 203, 231, 162, 270, 79},
		{638, 576, 516, 241, 272, 192, 322, 79},
		{696, 629, 565, 264, 297, 209, 353, 79},
		{754, 682, 613, 287, 323, 227, 383, 79},
		{813, 736, 662, 310, 348, 244, 414, 79}
	}
};

static const int freq_idx_mapping_tbl_sb[8] = {0, 3, 6, 8, 9, 11, 12, 14};

static const int freq_idx_mapping_tbl_sb_r[16] = {0, 1, 1, 1, 2, 2, 2, 3, 3, 4, 5, 5, 6, 7, 7, 7};

static const int freq_idx_mapping_tbl_sb_big[8] = {0, 3, 6, 8, 9, 10, 12, 15};

static const int freq_idx_mapping_tbl_sb_big_r[16] = {0, 1, 1, 1, 2, 2, 2, 3, 3, 4, 5, 6, 6, 7, 7, 7};


#define PPM_ET_MAX	7

/*
 * @budget, @cur: table power units; @opp16: OPP index (0 = fastest) of LL, L,
 * B now; @n: online cores; @little_limited: the LL/L clusters run at their
 * last limit. Writes the limit as an OPP index, 15 = lowest. Cores are never
 * taken offline here: where the vendor drops the last A72, it gets 15.
 */
static void ppm_limits(int budget, int cur, const int opp16[3], const int n[3],
		       bool little_limited, int lim[3])
{
	int nb = n[2], nl = n[1], nll = n[0], d = budget - cur, guard;
	int ob, ol;

	/* LL and L share a buck: the vendor uses L's OPP for both */
	ol = freq_idx_mapping_tbl_sb_r[nl ? opp16[1] : opp16[0]];
	ob = freq_idx_mapping_tbl_sb_big_r[opp16[2]];

	for (guard = 0; d >= 0 && guard < 64; guard++) {
		int pick = -1, best = 0, pw = 0;

		if (nb > 0 && ob > 0 && d > delta_power_b_sb[nb][ob - 1]) {
			best = efficiency_b_sb[nb][ob - 1];
			pw = delta_power_b_sb[nb][ob - 1];
			pick = 0;
		}
		if (nl + nll > 0 && ol > 0 &&
		    d > delta_power_lxll_sb[nl][nll][ol - 1] &&
		    efficiency_lxll_sb[nl][nll][ol - 1] > best &&
		    (little_limited || ob == 0 || nb == 0)) {
			pw = delta_power_lxll_sb[nl][nll][ol - 1];
			pick = 1;
		}
		if (pick < 0)
			break;
		if (pick)
			ol--;
		else
			ob--;
		d -= pw;
	}

	for (guard = 0; d < 0 && guard < 128; guard++) {
		int pick = -1, least = 10000, pw = 0;

		if (nb > 0) {
			least = efficiency_b_sb[nb][ob];
			pw = delta_power_b_sb[nb][ob];
			pick = 0;
		}
		if (nl + nll > 0 && efficiency_lxll_sb[nl][nll][ol] < least) {
			pw = delta_power_lxll_sb[nl][nll][ol];
			pick = 1;
		}
		if (pick < 0)
			break;
		if (pick) {
			if (ol < PPM_ET_MAX)
				ol++;
			else if (nl > 1 || (nl && nll))
				nl--;
			else if (nll > 1)
				nll--;
			else
				break;
		} else {
			if (ob < PPM_ET_MAX)
				ob++;
			else
				nb--;
		}
		d += pw;
	}

	lim[0] = lim[1] = freq_idx_mapping_tbl_sb[ol];
	lim[2] = nb > 0 ? freq_idx_mapping_tbl_sb_big[ob] : 15;
}
