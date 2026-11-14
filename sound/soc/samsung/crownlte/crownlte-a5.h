/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte audio stage A5 (Documentation/crownlte/audio-a5.md): what the
 * ABOX ASoC driver (abox-a5.c) and the star-madera machine driver
 * (star-a5.c) share.
 */
#ifndef __SND_SOC_CROWNLTE_A5_H
#define __SND_SOC_CROWNLTE_A5_H

#include <linux/types.h>

struct device;
struct snd_soc_pcm_runtime;
struct snd_pcm_hw_params;

/*
 * DAI indexes of the ABOX component (#sound-dai-cells = <1>), = the 4.9
 * abox DAIs (0..15) followed by the 4.9 UAIF/DSIF components and the
 * placeholders that keep the 4.9 PCM numbering (VTS, DP) and refuse to open.
 */
enum crownlte_a5_dai {
	A5_RDMA0 = 0,
	A5_WDMA0 = 8,
	A5_SIFS0 = 13,
	A5_UAIF0 = 16,
	A5_DSIF = 20,
	A5_VTS_TRI = 21,
	A5_VTS_REC = 22,
	A5_DP = 23,
	A5_NUM_DAIS = 24,
};
#define A5_NUM_RDMA	8
#define A5_NUM_WDMA	5
#define A5_NUM_SIFS	3
#define A5_NUM_UAIF	4

/*
 * The A5 speaker gate: every refused attempt to route audio towards the
 * MAX98512 amps (UAIF1, UAIF4, the amp DSM controls) or to a codec output
 * other than HPOUT2 is counted here and logged with @what (static string).
 */
void crownlte_a5_speaker_route_dropped(struct device *dev, const char *what);
unsigned int crownlte_a5_speaker_routes_dropped(void);

/* BE hw_params fixup for the UAIF, DSIF and SIFS links (4.9 abox_hw_params_fixup_helper) */
int crownlte_abox_a5_be_fixup(struct snd_soc_pcm_runtime *rtd,
			      struct snd_pcm_hw_params *params);
/* the UAIF bit clock runs freely (Q-channel off) while tristate is 0 (4.9 set_tristate) */
int crownlte_abox_a5_uaif_tristate(struct snd_soc_pcm_runtime *rtd, int tristate);

/* for the A5 self-test: firmware components and controls registered so far */
unsigned int crownlte_abox_a5_fw_components(unsigned int *controls);
/* A5b: 1 once the ABOX register cache is synced (service running), 0 pending, -errno */
int crownlte_abox_a5_svc_up(void);
/*
 * int10 r2: the card quarantined audio for this boot (star-a5
 * a5_fail_closed()): opens waiting for the ABOX to become usable wake up
 * and fail, later ones fail at once.
 */
void crownlte_abox_a5_quarantine(void);

/*
 * star-a5.c: -EIO (logged once, counted in blocked_refusals) if the
 * Star-Madera card of @rtd blocked audio for this boot, else 0.
 */
int crownlte_a5_card_blocked(struct snd_soc_pcm_runtime *rtd, const char *op);

#endif /* __SND_SOC_CROWNLTE_A5_H */
