// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2021, Linaro Limited

#include <dt-bindings/firmware/qcom,scm.h>
#include <dt-bindings/soc/qcom,gpr.h>
#include <linux/dma-mapping.h>
#include <linux/err.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include <sound/soc-dapm.h>
#include <asm/div64.h>
#include <asm/dma.h>
#include "q6apm.h"
#include "q6dsp-common.h"

#define DRV_NAME "q6apm-dai"
#define POS_BUFFER_BYTES	4096

#define PLAYBACK_MIN_NUM_PERIODS	2
#define PLAYBACK_MAX_NUM_PERIODS	8
#define PLAYBACK_MAX_PERIOD_SIZE	65536
#define PLAYBACK_MIN_PERIOD_SIZE	128
#define CAPTURE_MIN_NUM_PERIODS		2
#define CAPTURE_MAX_NUM_PERIODS		8
#define CAPTURE_MAX_PERIOD_SIZE		65536
#define CAPTURE_MIN_PERIOD_SIZE		6144
#define BUFFER_BYTES_MAX (PLAYBACK_MAX_NUM_PERIODS * PLAYBACK_MAX_PERIOD_SIZE)
#define BUFFER_BYTES_MIN (PLAYBACK_MIN_NUM_PERIODS * PLAYBACK_MIN_PERIOD_SIZE)
#define COMPR_PLAYBACK_MAX_FRAGMENT_SIZE (128 * 1024)
#define COMPR_PLAYBACK_MAX_NUM_FRAGMENTS (16 * 4)
#define COMPR_PLAYBACK_MIN_FRAGMENT_SIZE (8 * 1024)
#define COMPR_PLAYBACK_MIN_NUM_FRAGMENTS (4)
#define SID_MASK_DEFAULT	0xF

#define Q6APM_MAX_SCM_REGIONS	16
#define Q6APM_POOL_MAX_STREAMS	8

struct q6apm_scm_region {
	phys_addr_t addr;
	size_t size;
	u64 src_perms;
	bool assigned;
};

static const struct snd_compr_codec_caps q6apm_compr_caps = {
	.num_descriptors = 1,
	.descriptor[0].max_ch = 2,
	.descriptor[0].sample_rates = {	8000, 11025, 12000, 16000, 22050,
					24000, 32000, 44100, 48000, 88200,
					96000, 176400, 192000 },
	.descriptor[0].num_sample_rates = 13,
	.descriptor[0].bit_rate[0] = 320,
	.descriptor[0].bit_rate[1] = 128,
	.descriptor[0].num_bitrates = 2,
	.descriptor[0].profiles = 0,
	.descriptor[0].modes = SND_AUDIOCHANMODE_MP3_STEREO,
	.descriptor[0].formats = 0,
};

enum stream_state {
	Q6APM_STREAM_IDLE = 0,
	Q6APM_STREAM_STOPPED,
	Q6APM_STREAM_RUNNING,
};

struct q6apm_dai_rtd {
	struct snd_pcm_substream *substream;
	struct snd_compr_stream *cstream;
	struct snd_codec codec;
	struct snd_compr_params codec_param;
	struct snd_dma_buffer dma_buffer;
	struct sh_mem_pull_push_mode_position_buffer *pos_buffer;
	uint32_t last_pos_index;
	phys_addr_t phys;
	phys_addr_t pos_phys;
	unsigned int pcm_size;
	unsigned int push_pull_size;
	unsigned int pcm_count;
	unsigned int periods;
	uint64_t bytes_sent;
	uint64_t bytes_received;
	uint64_t copied_total;
	uint16_t bits_per_sample;
	snd_pcm_uframes_t queue_ptr;
	unsigned int in_flight;
	struct device *dev;
	bool next_track;
	enum stream_state state;
	struct q6apm_graph *graph;
	spinlock_t lock;
	bool notify_on_drain;
};

struct q6apm_dai_data {
	struct device *dev;
	long long sid;
	bool use_scm_assign;
	bool has_reserved_mem;
	size_t reserved_buf_size;
	struct mutex scm_lock; /* protects scm_regions and num_scm_regions */
	struct q6apm_scm_region scm_regions[Q6APM_MAX_SCM_REGIONS];
	int num_scm_regions;
};

static int q6apm_dai_scm_assign(struct q6apm_dai_data *pdata,
				phys_addr_t addr, size_t size)
{
	struct qcom_scm_vmperm dst[] = {
		{ .vmid = QCOM_SCM_VMID_HLOS, .perm = QCOM_SCM_PERM_RW },
		{ .vmid = QCOM_SCM_VMID_MSS_MSA, .perm = QCOM_SCM_PERM_RW },
		{ .vmid = QCOM_SCM_VMID_LPASS, .perm = QCOM_SCM_PERM_RW },
	};
	struct q6apm_scm_region *r;
	u64 src = BIT(QCOM_SCM_VMID_HLOS);
	int ret;

	mutex_lock(&pdata->scm_lock);

	if (pdata->num_scm_regions >= Q6APM_MAX_SCM_REGIONS) {
		mutex_unlock(&pdata->scm_lock);
		return -ENOSPC;
	}

	ret = qcom_scm_assign_mem(addr, size, &src, dst, ARRAY_SIZE(dst));
	if (ret) {
		mutex_unlock(&pdata->scm_lock);
		return ret;
	}

	r = &pdata->scm_regions[pdata->num_scm_regions++];
	r->addr = addr;
	r->size = size;
	r->src_perms = src;
	r->assigned = true;

	mutex_unlock(&pdata->scm_lock);

	return 0;
}

static void q6apm_dai_scm_unassign(struct q6apm_dai_data *pdata,
				   phys_addr_t addr)
{
	struct qcom_scm_vmperm hlos = {
		.vmid = QCOM_SCM_VMID_HLOS,
		.perm = QCOM_SCM_PERM_RW,
	};
	int i;

	mutex_lock(&pdata->scm_lock);

	for (i = 0; i < pdata->num_scm_regions; i++) {
		if (pdata->scm_regions[i].addr != addr ||
		    !pdata->scm_regions[i].assigned)
			continue;

		if (qcom_scm_assign_mem(addr, pdata->scm_regions[i].size,
					&pdata->scm_regions[i].src_perms,
					&hlos, 1)) {
			dev_err(pdata->dev, "SCM unassign %pa failed\n", &addr);
			mutex_unlock(&pdata->scm_lock);
			return;
		}

		pdata->scm_regions[i].assigned = false;
		pdata->num_scm_regions--;
		pdata->scm_regions[i] = pdata->scm_regions[pdata->num_scm_regions];
		mutex_unlock(&pdata->scm_lock);
		return;
	}

	mutex_unlock(&pdata->scm_lock);
}

static void q6apm_dai_scm_cleanup(void *data)
{
	struct q6apm_dai_data *pdata = data;
	int i;

	for (i = pdata->num_scm_regions - 1; i >= 0; i--) {
		if (pdata->scm_regions[i].assigned)
			q6apm_dai_scm_unassign(pdata,
					       pdata->scm_regions[i].addr);
	}
}

static void q6apm_dai_reserved_mem_release(void *data)
{
	of_reserved_mem_device_release(data);
}

static const struct snd_pcm_hardware q6apm_dai_hardware_capture = {
	.info =                 (SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_BLOCK_TRANSFER |
				 SNDRV_PCM_INFO_MMAP_VALID | SNDRV_PCM_INFO_INTERLEAVED |
				 SNDRV_PCM_INFO_PAUSE | SNDRV_PCM_INFO_RESUME |
				 SNDRV_PCM_INFO_NO_REWINDS | SNDRV_PCM_INFO_SYNC_APPLPTR |
				 SNDRV_PCM_INFO_BATCH),
	.formats =              (SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S24_LE),
	.rates =                SNDRV_PCM_RATE_8000_48000,
	.rate_min =             8000,
	.rate_max =             48000,
	.channels_min =         2,
	.channels_max =         4,
	.buffer_bytes_max =     CAPTURE_MAX_NUM_PERIODS * CAPTURE_MAX_PERIOD_SIZE,
	.period_bytes_min =	CAPTURE_MIN_PERIOD_SIZE,
	.period_bytes_max =     CAPTURE_MAX_PERIOD_SIZE,
	.periods_min =          CAPTURE_MIN_NUM_PERIODS,
	.periods_max =          CAPTURE_MAX_NUM_PERIODS,
	.fifo_size =            0,
};

static const struct snd_pcm_hardware q6apm_dai_hardware_playback = {
	.info =                 (SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_BLOCK_TRANSFER |
				 SNDRV_PCM_INFO_MMAP_VALID | SNDRV_PCM_INFO_INTERLEAVED |
				 SNDRV_PCM_INFO_PAUSE | SNDRV_PCM_INFO_RESUME |
				 SNDRV_PCM_INFO_NO_REWINDS | SNDRV_PCM_INFO_SYNC_APPLPTR |
				 SNDRV_PCM_INFO_BATCH),
	.formats =              (SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S24_LE),
	.rates =                SNDRV_PCM_RATE_8000_192000,
	.rate_min =             8000,
	.rate_max =             192000,
	.channels_min =         2,
	.channels_max =         8,
	.buffer_bytes_max =     (PLAYBACK_MAX_NUM_PERIODS * PLAYBACK_MAX_PERIOD_SIZE),
	.period_bytes_min =	PLAYBACK_MIN_PERIOD_SIZE,
	.period_bytes_max =     PLAYBACK_MAX_PERIOD_SIZE,
	.periods_min =          PLAYBACK_MIN_NUM_PERIODS,
	.periods_max =          PLAYBACK_MAX_NUM_PERIODS,
	.fifo_size =            0,
};

static int q6apm_dai_queue_playback(struct snd_pcm_substream *substream);

static void event_handler(uint32_t opcode, uint32_t token, void *payload, void *priv)
{
	struct q6apm_dai_rtd *prtd = priv;
	struct snd_pcm_substream *substream = prtd->substream;

	switch (opcode) {
	case APM_CLIENT_EVENT_WATERMARK_EVENT:
		snd_pcm_period_elapsed(substream);
		break;
	case APM_CLIENT_EVENT_CMD_EOS_DONE:
		prtd->state = Q6APM_STREAM_STOPPED;
		break;
	case APM_CLIENT_EVENT_DATA_WRITE_DONE:
		scoped_guard(pcm_stream_lock_irqsave, substream) {
			if (prtd->in_flight)
				prtd->in_flight--;
			snd_pcm_period_elapsed_under_stream_lock(substream);
			/* The returned buffer may be needed for data already written. */
			q6apm_dai_queue_playback(substream);
		}

		break;
	case APM_CLIENT_EVENT_DATA_READ_DONE:
		snd_pcm_period_elapsed(substream);
		if (prtd->state == Q6APM_STREAM_RUNNING)
			q6apm_read(prtd->graph);

		break;
	default:
		break;
	}
}

static void event_handler_compr(uint32_t opcode, uint32_t token,
				void *payload, void *priv)
{
	struct q6apm_dai_rtd *prtd = priv;
	struct snd_compr_stream *substream = prtd->cstream;
	uint32_t wflags = 0;
	uint64_t avail;
	uint32_t bytes_written, bytes_to_write;
	bool is_last_buffer = false;

	guard(spinlock_irqsave)(&prtd->lock);
	switch (opcode) {
	case APM_CLIENT_EVENT_CMD_EOS_DONE:
		if (prtd->notify_on_drain) {
			snd_compr_drain_notify(prtd->cstream);
			prtd->notify_on_drain = false;
		} else {
			prtd->state = Q6APM_STREAM_STOPPED;
		}
		break;
	case APM_CLIENT_EVENT_DATA_WRITE_DONE:
		bytes_written = token >> APM_WRITE_TOKEN_LEN_SHIFT;
		prtd->copied_total += bytes_written;
		snd_compr_fragment_elapsed(substream);

		if (prtd->state != Q6APM_STREAM_RUNNING)
			break;

		avail = prtd->bytes_received - prtd->bytes_sent;

		if (avail > prtd->pcm_count) {
			bytes_to_write = prtd->pcm_count;
		} else {
			if (substream->partial_drain || prtd->notify_on_drain)
				is_last_buffer = true;
			bytes_to_write = avail;
		}

		if (bytes_to_write) {
			if (substream->partial_drain && is_last_buffer)
				wflags |= APM_LAST_BUFFER_FLAG;

			q6apm_write_async(prtd->graph,
						bytes_to_write, 0, 0, wflags);

			prtd->bytes_sent += bytes_to_write;

			if (prtd->notify_on_drain && is_last_buffer)
				audioreach_shared_memory_send_eos(prtd->graph);
		}

		break;
	default:
		break;
	}
}

static int q6apm_dai_prepare(struct snd_soc_component *component,
			     struct snd_pcm_substream *substream)
{
	struct snd_pcm_runtime *runtime = substream->runtime;
	struct q6apm_dai_rtd *prtd = runtime->private_data;
	struct audioreach_module_config cfg = {};
	struct device *dev = component->dev;
	struct q6apm_dai_data *pdata;
	int ret;

	pdata = snd_soc_component_get_drvdata(component);
	if (!pdata)
		return -EINVAL;

	if (!prtd || !prtd->graph) {
		dev_err(dev, "%s: private data null or audio client freed\n", __func__);
		return -EINVAL;
	}

	cfg.direction = substream->stream;
	cfg.sample_rate = runtime->rate;
	cfg.num_channels = runtime->channels;
	cfg.bit_width = prtd->bits_per_sample;
	cfg.fmt = SND_AUDIOCODEC_PCM;
	ret = q6dsp_map_channels(cfg.channel_map, runtime->channels);
	if (ret)
		return ret;

	/*
	 * A second prepare finds the stream running. Stop .ack from queueing
	 * while the graph and its buffers are replaced.
	 */
	snd_pcm_stream_lock_irq(substream);
	if (prtd->state == Q6APM_STREAM_RUNNING)
		prtd->state = Q6APM_STREAM_STOPPED;
	/* ALSA sets appl_ptr to 0 after a successful prepare */
	prtd->queue_ptr = 0;
	snd_pcm_stream_unlock_irq(substream);

	if (prtd->state) {
		/* clear the previous setup if any  */
		q6apm_graph_stop(prtd->graph);
		q6apm_free_fragments(prtd->graph, substream->stream);
	}

	prtd->last_pos_index = 0;
	/* The graph gets a new set of buffers and starts with none queued. */
	snd_pcm_stream_lock_irq(substream);
	prtd->in_flight = 0;
	snd_pcm_stream_unlock_irq(substream);
	prtd->pcm_count = snd_pcm_lib_period_bytes(substream);
	if (q6apm_is_graph_in_push_pull_mode(prtd->graph)) {
		if (prtd->pcm_size != prtd->push_pull_size) {
			ret = q6apm_push_pull_config(prtd->graph, prtd->phys, prtd->pos_phys,
						     prtd->pcm_size);
			if (ret < 0) {
				dev_err(dev, "Push/Pull config failed rc = %d\n", ret);
				return ret;
			}

			ret = q6apm_register_watermark_event(prtd->graph,
							     prtd->pcm_size / prtd->periods,
							     prtd->periods);
			if (ret < 0) {
				dev_err(dev, "WaterMark event config failed rc = %d\n", ret);
				return ret;
			}
			prtd->push_pull_size = prtd->pcm_size;
		}
	} else {
		ret = q6apm_alloc_fragments(prtd->graph, substream->stream, prtd->phys,
					(prtd->pcm_size / prtd->periods), prtd->periods);
		if (ret < 0) {
			dev_err(dev, "Audio Start: Buffer Allocation failed rc = %d\n",	ret);
			return ret;
		}

	}

	ret = q6apm_graph_media_format_pcm(prtd->graph, &cfg);
	if (ret < 0) {
		dev_err(dev, "%s: CMD Format block failed\n", __func__);
		return ret;
	}

	/* rate and channels are sent to audio driver */
	ret = q6apm_graph_media_format_shmem(prtd->graph, &cfg);
	if (ret < 0) {
		dev_err(dev, "Failed to set media format %d\n", ret);
		return ret;
	}

	ret = q6apm_graph_prepare(prtd->graph);
	if (ret) {
		dev_err(dev, "Failed to prepare Graph %d\n", ret);
		return ret;
	}

	ret = q6apm_graph_start(prtd->graph);
	if (ret) {
		dev_err(dev, "Failed to Start Graph %d\n", ret);
		return ret;
	}
	if (!q6apm_is_graph_in_push_pull_mode(prtd->graph)) {
		if (substream->stream == SNDRV_PCM_STREAM_CAPTURE) {
			int i;
			/* Queue the buffers for Capture ONLY after graph is started */
			for (i = 0; i < runtime->periods; i++)
				q6apm_read(prtd->graph);
		}
	}

	/* Now that graph as been prepared and started update the internal state accordingly */
	snd_pcm_stream_lock_irq(substream);
	prtd->state = Q6APM_STREAM_RUNNING;
	snd_pcm_stream_unlock_irq(substream);

	return 0;
}

/*
 * Give queue_ptr its ring offset back relative to hw_ptr. Called with the
 * stream lock held after hw_ptr moved without it.
 */
static void q6apm_dai_align_queue(struct snd_pcm_substream *substream)
{
	struct snd_pcm_runtime *runtime = substream->runtime;
	struct q6apm_dai_rtd *prtd = runtime->private_data;
	snd_pcm_uframes_t hw_ptr = runtime->status->hw_ptr;
	snd_pcm_uframes_t ahead;

	ahead = (prtd->queue_ptr % runtime->buffer_size + runtime->buffer_size -
		 hw_ptr % runtime->buffer_size) % runtime->buffer_size;
	/*
	 * The offset is 0 both for an empty and for a full queue. A running
	 * stream with every buffer queued continues with the buffers the DSP
	 * holds. A paused stream can have them played before its hw_ptr moves
	 * again, so a stream that is not running queues what is written from
	 * here on.
	 */
	if (!ahead && snd_pcm_running(substream) && prtd->in_flight == runtime->periods)
		ahead = runtime->buffer_size;

	prtd->queue_ptr = (hw_ptr + ahead) % runtime->boundary;
}

/* Queue the periods written and not yet queued. Called with the stream lock held. */
static int q6apm_dai_queue_playback(struct snd_pcm_substream *substream)
{
	struct snd_pcm_runtime *runtime = substream->runtime;
	struct q6apm_dai_rtd *prtd = runtime->private_data;
	snd_pcm_sframes_t ahead, pending;
	int i, ret, avail_periods;

	/*
	 * ALSA calls .ack whenever appl_ptr moves, also after a stop and
	 * before the next prepare. The graph has no queue to fill then, and
	 * queue_ptr is out of step with appl_ptr until prepare resets both.
	 */
	if (prtd->state != Q6APM_STREAM_RUNNING)
		return 0;

	/* A drop before start does not reach the trigger callback. */
	switch (runtime->state) {
	case SNDRV_PCM_STATE_PREPARED:
	case SNDRV_PCM_STATE_RUNNING:
	case SNDRV_PCM_STATE_PAUSED:
	case SNDRV_PCM_STATE_DRAINING:
		break;
	default:
		return 0;
	}

	/* Frames queued that hw_ptr has not passed yet, at most one ring. */
	ahead = prtd->queue_ptr - runtime->status->hw_ptr;
	if (ahead < 0)
		ahead += runtime->boundary;
	if (ahead > runtime->buffer_size) {
		q6apm_dai_align_queue(substream);
		ahead = prtd->queue_ptr - runtime->status->hw_ptr;
		if (ahead < 0)
			ahead += runtime->boundary;
	}

	/* Nothing to queue until appl_ptr has passed queue_ptr. */
	pending = snd_pcm_playback_hw_avail(runtime) - ahead;
	if (pending <= 0)
		return 0;

	/* Leave the buffers the DSP still holds alone. */
	avail_periods = min_t(snd_pcm_sframes_t, pending / runtime->period_size,
			      (snd_pcm_sframes_t)runtime->periods -
			      (snd_pcm_sframes_t)prtd->in_flight);
	for (i = 0; i < avail_periods; i++) {
		ret = q6apm_write_async(prtd->graph, prtd->pcm_count, 0, 0, NO_TIMESTAMP);
		if (ret < 0) {
			dev_err(prtd->dev, "Error queuing playback buffer %d\n", ret);
			/*
			 * The core has moved on to its next buffer. Only a
			 * prepare brings queue_ptr back in step with it.
			 */
			snd_pcm_stop(substream, SNDRV_PCM_STATE_XRUN);
			return ret;
		}
		prtd->in_flight++;
		prtd->queue_ptr += runtime->period_size;
		if (prtd->queue_ptr >= runtime->boundary)
			prtd->queue_ptr -= runtime->boundary;
	}

	return 0;
}

static int q6apm_dai_ack(struct snd_soc_component *component, struct snd_pcm_substream *substream)
{
	struct snd_pcm_runtime *runtime = substream->runtime;
	struct q6apm_dai_rtd *prtd = runtime->private_data;

	if (q6apm_is_graph_in_push_pull_mode(prtd->graph))
		return 0;

	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK)
		return q6apm_dai_queue_playback(substream);

	return 0;
}

/*
 * A PCM reset, which ALSA also runs at the end of every prepare, moves
 * hw_ptr: modulo the buffer size on a running stream, to 0 otherwise.
 * appl_ptr follows it without a call to .ack. The buffers the DSP holds
 * stay with it, so keep queue_ptr in step with the ring.
 */
static int q6apm_dai_ioctl(struct snd_soc_component *component,
			   struct snd_pcm_substream *substream,
			   unsigned int cmd, void *arg)
{
	struct snd_pcm_runtime *runtime = substream->runtime;
	struct q6apm_dai_rtd *prtd = runtime->private_data;
	int ret;

	ret = snd_pcm_lib_ioctl(substream, cmd, arg);
	if (ret < 0 || cmd != SNDRV_PCM_IOCTL1_RESET ||
	    substream->stream != SNDRV_PCM_STREAM_PLAYBACK ||
	    q6apm_is_graph_in_push_pull_mode(prtd->graph))
		return ret;

	guard(pcm_stream_lock_irq)(substream);
	q6apm_dai_align_queue(substream);

	return 0;
}

static int q6apm_dai_trigger(struct snd_soc_component *component,
			     struct snd_pcm_substream *substream, int cmd)
{
	struct snd_pcm_runtime *runtime = substream->runtime;
	struct q6apm_dai_rtd *prtd = runtime->private_data;
	int ret = 0;

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
	case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
		break;
	case SNDRV_PCM_TRIGGER_STOP:
		/* TODO support be handled via SoftPause Module */
		prtd->state = Q6APM_STREAM_STOPPED;
		prtd->queue_ptr = 0;
		prtd->last_pos_index = 0;
		break;
	case SNDRV_PCM_TRIGGER_SUSPEND:
	case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
		break;
	default:
		ret = -EINVAL;
		break;
	}

	return ret;
}

static int q6apm_dai_open(struct snd_soc_component *component,
			  struct snd_pcm_substream *substream)
{
	struct snd_pcm_runtime *runtime = substream->runtime;
	struct snd_soc_pcm_runtime *soc_prtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(soc_prtd, 0);
	struct device *dev = component->dev;
	struct q6apm_dai_data *pdata;
	struct q6apm_dai_rtd *prtd;
	int graph_id, ret;

	graph_id = cpu_dai->driver->id;

	pdata = snd_soc_component_get_drvdata(component);
	if (!pdata) {
		dev_err(dev, "Drv data not found ..\n");
		return -EINVAL;
	}

	prtd = kzalloc_obj(*prtd);
	if (prtd == NULL)
		return -ENOMEM;

	spin_lock_init(&prtd->lock);
	prtd->dev = dev;
	prtd->substream = substream;
	prtd->graph = q6apm_graph_open(dev, event_handler, prtd, graph_id, substream->stream);
	if (IS_ERR(prtd->graph)) {
		dev_err(dev, "%s: Could not allocate memory\n", __func__);
		ret = PTR_ERR(prtd->graph);
		goto err;
	}

	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK)
		runtime->hw = q6apm_dai_hardware_playback;
	else if (substream->stream == SNDRV_PCM_STREAM_CAPTURE)
		runtime->hw = q6apm_dai_hardware_capture;

	/* Ensure that buffer size is a multiple of period size */
	ret = snd_pcm_hw_constraint_integer(runtime, SNDRV_PCM_HW_PARAM_PERIODS);
	if (ret < 0) {
		dev_err(dev, "snd_pcm_hw_constraint_integer failed\n");
		goto err;
	}

	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		size_t buf_max = pdata->has_reserved_mem ? pdata->reserved_buf_size :
							   BUFFER_BYTES_MAX;

		ret = snd_pcm_hw_constraint_minmax(runtime, SNDRV_PCM_HW_PARAM_BUFFER_BYTES,
						   BUFFER_BYTES_MIN, buf_max);
		if (ret < 0) {
			dev_err(dev, "constraint for buffer bytes min max ret = %d\n", ret);
			goto err;
		}
	}

	/* setup 10ms latency to accommodate DSP restrictions */
	ret = snd_pcm_hw_constraint_step(runtime, 0, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, 480);
	if (ret < 0) {
		dev_err(dev, "constraint for period bytes step ret = %d\n", ret);
		goto err;
	}

	ret = snd_pcm_hw_constraint_step(runtime, 0, SNDRV_PCM_HW_PARAM_BUFFER_SIZE, 480);
	if (ret < 0) {
		dev_err(dev, "constraint for buffer bytes step ret = %d\n", ret);
		goto err;
	}

	runtime->private_data = prtd;
	runtime->dma_bytes = pdata->has_reserved_mem ? pdata->reserved_buf_size :
						       BUFFER_BYTES_MAX;
	if (pdata->sid < 0)
		prtd->phys = substream->dma_buffer.addr;
	else
		prtd->phys = substream->dma_buffer.addr | (pdata->sid << 32);

	if (q6apm_is_graph_in_push_pull_mode(prtd->graph)) {
		size_t buf_max = pdata->has_reserved_mem ? pdata->reserved_buf_size :
							   BUFFER_BYTES_MAX;
		void *pos_buffer;

		prtd->pos_phys = prtd->phys + buf_max;
		pos_buffer = (void *)(substream->dma_buffer.area + buf_max);
		prtd->pos_buffer = (struct sh_mem_pull_push_mode_position_buffer *)(pos_buffer);
	}

	return 0;
err:
	if (!IS_ERR_OR_NULL(prtd->graph))
		q6apm_graph_close(prtd->graph);
	kfree(prtd);

	return ret;
}

static int q6apm_dai_close(struct snd_soc_component *component,
			   struct snd_pcm_substream *substream)
{
	struct snd_pcm_runtime *runtime = substream->runtime;
	struct q6apm_dai_rtd *prtd = runtime->private_data;

	if (prtd->state) {
		/* only stop graph that is started */
		q6apm_graph_stop(prtd->graph);
		q6apm_free_fragments(prtd->graph, substream->stream);
	}

	q6apm_graph_close(prtd->graph);
	prtd->graph = NULL;
	kfree(prtd);
	runtime->private_data = NULL;

	return 0;
}

static snd_pcm_uframes_t q6apm_dai_pointer(struct snd_soc_component *component,
					   struct snd_pcm_substream *substream)
{
	struct snd_pcm_runtime *runtime = substream->runtime;
	struct q6apm_dai_rtd *prtd = runtime->private_data;
	snd_pcm_uframes_t ptr;

	if (q6apm_is_graph_in_push_pull_mode(prtd->graph)) {
		int retries = 10;
		uint32_t index, fc1, fc2;

		/* index is valid if frame_counter does not change while reading. */
		do {
			fc1 = READ_ONCE(prtd->pos_buffer->frame_counter);
			index = READ_ONCE(prtd->pos_buffer->index);
			fc2 = READ_ONCE(prtd->pos_buffer->frame_counter);
		} while (fc1 != fc2 && --retries);

		if (fc1 != fc2)
			index = prtd->last_pos_index;
		else
			prtd->last_pos_index = index;

		ptr = bytes_to_frames(runtime, index);
		return ptr;
	}
	/*
	 * The hw pointer counts the period buffers the DSP has returned in
	 * this lap, 1..periods. A full lap is the start of the ring again:
	 * report 0 rather than one frame less, so that the position of a
	 * drained buffer reaches appl_ptr and ALSA sees the underrun.
	 */
	ptr = q6apm_get_hw_pointer(prtd->graph, substream->stream) % runtime->periods;

	return ptr * runtime->period_size;
}

static int q6apm_dai_hw_params(struct snd_soc_component *component,
			       struct snd_pcm_substream *substream,
			       struct snd_pcm_hw_params *params)
{
	struct snd_pcm_runtime *runtime = substream->runtime;
	struct q6apm_dai_rtd *prtd = runtime->private_data;

	prtd->pcm_size = params_buffer_bytes(params);
	prtd->periods = params_periods(params);

	switch (params_format(params)) {
	case SNDRV_PCM_FORMAT_S16_LE:
		prtd->bits_per_sample = 16;
		break;
	case SNDRV_PCM_FORMAT_S24_LE:
		prtd->bits_per_sample = 24;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static int q6apm_dai_memory_map(struct snd_soc_component *component,
				struct snd_pcm_substream *substream,
				int graph_id, bool is_push_pull)
{
	struct q6apm_dai_data *pdata;
	struct device *dev = component->dev;
	size_t buf_max;
	phys_addr_t phys;
	int ret;

	pdata = snd_soc_component_get_drvdata(component);
	if (!pdata) {
		dev_err(component->dev, "Drv data not found ..\n");
		return -EINVAL;
	}

	buf_max = pdata->has_reserved_mem ? pdata->reserved_buf_size :
					    BUFFER_BYTES_MAX;

	if (pdata->sid < 0)
		phys = substream->dma_buffer.addr;
	else
		phys = substream->dma_buffer.addr | (pdata->sid << 32);

	ret = q6apm_map_memory_fixed_region(dev, graph_id, phys, buf_max);
	if (ret < 0)
		dev_err(dev, "Audio Start: Buffer Allocation failed rc = %d\n",	ret);

	if (is_push_pull) {
		if (pdata->sid < 0)
			phys = substream->dma_buffer.addr + buf_max;
		else
			phys = (substream->dma_buffer.addr + buf_max) | (pdata->sid << 32);

		ret = q6apm_map_pos_buffer(dev, graph_id, phys, POS_BUFFER_BYTES);
		if (ret < 0)
			dev_err(dev, "Audio Start: Buffer Allocation failed rc = %d\n",	ret);
	} else {

	}

	return ret;
}

static int q6apm_dai_pcm_new(struct snd_soc_component *component, struct snd_soc_pcm_runtime *rtd)
{
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct q6apm_dai_data *pdata;
	struct snd_pcm *pcm = rtd->pcm;
	int size = BUFFER_BYTES_MAX + PAGE_SIZE;
	int graph_id, ret;
	bool is_push_pull;
	struct snd_pcm_substream *substream = NULL;

	pdata = snd_soc_component_get_drvdata(component);
	if (!pdata)
		return -EINVAL;

	if (pdata->has_reserved_mem)
		size = pdata->reserved_buf_size + PAGE_SIZE;

	graph_id = cpu_dai->driver->id;

	if (pcm->streams[SNDRV_PCM_STREAM_PLAYBACK].substream)
		substream = pcm->streams[SNDRV_PCM_STREAM_PLAYBACK].substream;
	else  if (pcm->streams[SNDRV_PCM_STREAM_CAPTURE].substream)
		substream = pcm->streams[SNDRV_PCM_STREAM_CAPTURE].substream;


	if (substream) {
		is_push_pull = q6apm_is_graph_in_push_pull_mode_from_id(component->dev,
									graph_id,
									substream->stream);
		if (is_push_pull)
			size += POS_BUFFER_BYTES;

		ret = snd_pcm_set_fixed_buffer_all(pcm, SNDRV_DMA_TYPE_DEV, component->dev, size);
		if (ret)
			return ret;

		if (pdata->use_scm_assign && !pdata->has_reserved_mem) {
			ret = q6apm_dai_scm_assign(pdata,
						   substream->dma_buffer.addr,
						   ALIGN(size, PAGE_SIZE));
			if (ret) {
				dev_err(component->dev,
					"SCM assign buffer failed: %d\n", ret);
				return ret;
			}
		}

		ret = q6apm_dai_memory_map(component, substream, graph_id, is_push_pull);
		if (ret) {
			if (pdata->use_scm_assign && !pdata->has_reserved_mem)
				q6apm_dai_scm_unassign(pdata,
						       substream->dma_buffer.addr);
			return ret;
		}
	}

	return 0;
}

static void q6apm_dai_memory_unmap(struct snd_soc_component *component,
				   struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *soc_prtd;
	struct snd_soc_dai *cpu_dai;
	int graph_id;

	soc_prtd = snd_soc_substream_to_rtd(substream);
	if (!soc_prtd)
		return;

	cpu_dai = snd_soc_rtd_to_cpu(soc_prtd, 0);
	if (!cpu_dai)
		return;

	graph_id = cpu_dai->driver->id;
	q6apm_unmap_memory_fixed_region(component->dev, graph_id);

	if (q6apm_is_graph_in_push_pull_mode_from_id(component->dev, graph_id, substream->stream))
		q6apm_unmap_pos_buffer(component->dev, graph_id);
}

static void q6apm_dai_pcm_free(struct snd_soc_component *component, struct snd_pcm *pcm)
{
	struct q6apm_dai_data *pdata;
	struct snd_pcm_substream *substream;

	pdata = snd_soc_component_get_drvdata(component);

	substream = pcm->streams[SNDRV_PCM_STREAM_CAPTURE].substream;
	if (substream) {
		q6apm_dai_memory_unmap(component, substream);
		if (pdata && pdata->use_scm_assign && !pdata->has_reserved_mem)
			q6apm_dai_scm_unassign(pdata,
					       substream->dma_buffer.addr);
	}

	substream = pcm->streams[SNDRV_PCM_STREAM_PLAYBACK].substream;
	if (substream) {
		q6apm_dai_memory_unmap(component, substream);
		if (pdata && pdata->use_scm_assign && !pdata->has_reserved_mem)
			q6apm_dai_scm_unassign(pdata,
					       substream->dma_buffer.addr);
	}
}

static int q6apm_dai_compr_open(struct snd_soc_component *component,
				struct snd_compr_stream *stream)
{
	struct snd_soc_pcm_runtime *rtd = stream->private_data;
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct snd_compr_runtime *runtime = stream->runtime;
	struct q6apm_dai_rtd *prtd;
	struct q6apm_dai_data *pdata;
	struct device *dev = component->dev;
	int ret, size;
	int graph_id;

	graph_id = cpu_dai->driver->id;
	pdata = snd_soc_component_get_drvdata(component);
	if (!pdata)
		return -EINVAL;

	prtd = kzalloc_obj(*prtd);
	if (prtd == NULL)
		return -ENOMEM;

	prtd->cstream = stream;
	prtd->graph = q6apm_graph_open(dev, event_handler_compr, prtd, graph_id,
					SNDRV_PCM_STREAM_PLAYBACK);
	if (IS_ERR(prtd->graph)) {
		ret = PTR_ERR(prtd->graph);
		kfree(prtd);
		return ret;
	}

	runtime->private_data = prtd;
	runtime->dma_bytes = BUFFER_BYTES_MAX;
	size = COMPR_PLAYBACK_MAX_FRAGMENT_SIZE * COMPR_PLAYBACK_MAX_NUM_FRAGMENTS;
	ret = snd_dma_alloc_pages(SNDRV_DMA_TYPE_DEV, dev, size, &prtd->dma_buffer);
	if (ret)
		goto err_close_graph;

	if (pdata->use_scm_assign && !pdata->has_reserved_mem) {
		ret = q6apm_dai_scm_assign(pdata, prtd->dma_buffer.addr,
					   ALIGN(size, PAGE_SIZE));
		if (ret) {
			dev_err(dev, "SCM assign compr buffer failed: %d\n",
				ret);
			snd_dma_free_pages(&prtd->dma_buffer);
			goto err_close_graph;
		}
	}

	if (pdata->sid < 0)
		prtd->phys = prtd->dma_buffer.addr;
	else
		prtd->phys = prtd->dma_buffer.addr | (pdata->sid << 32);

	snd_compr_set_runtime_buffer(stream, &prtd->dma_buffer);
	spin_lock_init(&prtd->lock);

	q6apm_enable_compress_module(dev, prtd->graph, true);
	return 0;

err_close_graph:
	runtime->private_data = NULL;
	q6apm_graph_close(prtd->graph);
	kfree(prtd);

	return ret;
}

static int q6apm_dai_compr_free(struct snd_soc_component *component,
				struct snd_compr_stream *stream)
{
	struct snd_compr_runtime *runtime = stream->runtime;
	struct q6apm_dai_rtd *prtd = runtime->private_data;
	struct q6apm_dai_data *pdata;

	pdata = snd_soc_component_get_drvdata(component);

	q6apm_graph_stop(prtd->graph);
	q6apm_free_fragments(prtd->graph, SNDRV_PCM_STREAM_PLAYBACK);
	q6apm_unmap_memory_fixed_region(component->dev, prtd->graph->id);
	q6apm_graph_close(prtd->graph);
	if (pdata && pdata->use_scm_assign && !pdata->has_reserved_mem)
		q6apm_dai_scm_unassign(pdata, prtd->dma_buffer.addr);
	snd_dma_free_pages(&prtd->dma_buffer);
	prtd->graph = NULL;
	kfree(prtd);
	runtime->private_data = NULL;

	return 0;
}

static int q6apm_dai_compr_get_caps(struct snd_soc_component *component,
				    struct snd_compr_stream *stream,
				    struct snd_compr_caps *caps)
{
	caps->direction = SND_COMPRESS_PLAYBACK;
	caps->min_fragment_size = COMPR_PLAYBACK_MIN_FRAGMENT_SIZE;
	caps->max_fragment_size = COMPR_PLAYBACK_MAX_FRAGMENT_SIZE;
	caps->min_fragments = COMPR_PLAYBACK_MIN_NUM_FRAGMENTS;
	caps->max_fragments = COMPR_PLAYBACK_MAX_NUM_FRAGMENTS;
	caps->num_codecs = 4;
	caps->codecs[0] = SND_AUDIOCODEC_MP3;
	caps->codecs[1] = SND_AUDIOCODEC_AAC;
	caps->codecs[2] = SND_AUDIOCODEC_FLAC;
	caps->codecs[3] = SND_AUDIOCODEC_OPUS_RAW;

	return 0;
}

static int q6apm_dai_compr_get_codec_caps(struct snd_soc_component *component,
					  struct snd_compr_stream *stream,
					  struct snd_compr_codec_caps *codec)
{
	switch (codec->codec) {
	case SND_AUDIOCODEC_MP3:
		*codec = q6apm_compr_caps;
		break;
	default:
		break;
	}

	return 0;
}

static int q6apm_dai_compr_pointer(struct snd_soc_component *component,
				   struct snd_compr_stream *stream,
				   struct snd_compr_tstamp64 *tstamp)
{
	struct snd_compr_runtime *runtime = stream->runtime;
	struct q6apm_dai_rtd *prtd = runtime->private_data;
	uint64_t temp_copied_total;

	guard(spinlock_irqsave)(&prtd->lock);
	tstamp->copied_total = prtd->copied_total;
	temp_copied_total = tstamp->copied_total;
	tstamp->byte_offset = do_div(temp_copied_total, prtd->pcm_size);

	return 0;
}

static int q6apm_dai_compr_trigger(struct snd_soc_component *component,
			    struct snd_compr_stream *stream, int cmd)
{
	struct snd_compr_runtime *runtime = stream->runtime;
	struct q6apm_dai_rtd *prtd = runtime->private_data;
	int ret = 0;

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
	case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
		ret = q6apm_write_async(prtd->graph, prtd->pcm_count, 0, 0, NO_TIMESTAMP);
		break;
	case SNDRV_PCM_TRIGGER_STOP:
		break;
	case SNDRV_PCM_TRIGGER_SUSPEND:
	case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
		break;
	case SND_COMPR_TRIGGER_NEXT_TRACK:
		prtd->next_track = true;
		break;
	case SND_COMPR_TRIGGER_DRAIN:
	case SND_COMPR_TRIGGER_PARTIAL_DRAIN:
		prtd->notify_on_drain = true;
		break;
	default:
		ret = -EINVAL;
		break;
	}

	return ret;
}

static int q6apm_dai_compr_ack(struct snd_soc_component *component, struct snd_compr_stream *stream,
			size_t count)
{
	struct snd_compr_runtime *runtime = stream->runtime;
	struct q6apm_dai_rtd *prtd = runtime->private_data;

	guard(spinlock_irqsave)(&prtd->lock);
	prtd->bytes_received += count;

	return count;
}

static int q6apm_dai_compr_set_params(struct snd_soc_component *component,
				      struct snd_compr_stream *stream,
				      struct snd_compr_params *params)
{
	struct snd_compr_runtime *runtime = stream->runtime;
	struct q6apm_dai_rtd *prtd = runtime->private_data;
	struct q6apm_dai_data *pdata;
	struct audioreach_module_config cfg = {};
	struct snd_codec *codec = &params->codec;
	int dir = stream->direction;
	int ret;

	pdata = snd_soc_component_get_drvdata(component);
	if (!pdata)
		return -EINVAL;

	if (runtime->buffer_size > prtd->dma_buffer.bytes)
		return -EINVAL;

	prtd->periods = runtime->fragments;
	prtd->pcm_count = runtime->fragment_size;
	prtd->pcm_size = runtime->fragments * runtime->fragment_size;
	prtd->bits_per_sample = 16;

	if (prtd->next_track != true) {
		memcpy(&prtd->codec, codec, sizeof(*codec));

		ret = q6apm_set_real_module_id(component->dev, prtd->graph, codec->id);
		if (ret)
			return ret;

		cfg.direction = dir;
		cfg.sample_rate = codec->sample_rate;
		cfg.num_channels = 2;
		cfg.bit_width = prtd->bits_per_sample;
		cfg.fmt = codec->id;
		ret = q6dsp_map_channels(cfg.channel_map, cfg.num_channels);
		if (ret)
			return ret;

		memcpy(&cfg.codec, codec, sizeof(*codec));

		ret = q6apm_graph_media_format_shmem(prtd->graph, &cfg);
		if (ret < 0)
			return ret;

		ret = q6apm_graph_media_format_pcm(prtd->graph, &cfg);
		if (ret)
			return ret;

		ret = q6apm_alloc_fragments(prtd->graph, SNDRV_PCM_STREAM_PLAYBACK,
					prtd->phys, (prtd->pcm_size / prtd->periods),
					prtd->periods);
		if (ret < 0)
			return -ENOMEM;

		ret = q6apm_graph_prepare(prtd->graph);
		if (ret)
			return ret;

		ret = q6apm_graph_start(prtd->graph);
		if (ret)
			return ret;

	} else {
		cfg.direction = dir;
		cfg.sample_rate = codec->sample_rate;
		cfg.num_channels = 2;
		cfg.bit_width = prtd->bits_per_sample;
		cfg.fmt = codec->id;
		memcpy(&cfg.codec, codec, sizeof(*codec));

		ret = audioreach_compr_set_param(prtd->graph,  &cfg);
		if (ret < 0)
			return ret;
	}
	prtd->state = Q6APM_STREAM_RUNNING;

	return 0;
}

static int q6apm_dai_compr_set_metadata(struct snd_soc_component *component,
					struct snd_compr_stream *stream,
					struct snd_compr_metadata *metadata)
{
	struct snd_compr_runtime *runtime = stream->runtime;
	struct q6apm_dai_rtd *prtd = runtime->private_data;
	int ret = 0;

	switch (metadata->key) {
	case SNDRV_COMPRESS_ENCODER_PADDING:
		q6apm_remove_trailing_silence(component->dev, prtd->graph,
					      metadata->value[0]);
		break;
	case SNDRV_COMPRESS_ENCODER_DELAY:
		q6apm_remove_initial_silence(component->dev, prtd->graph,
					     metadata->value[0]);
		break;
	default:
		ret = -EINVAL;
		break;
	}

	return ret;
}

static int q6apm_dai_compr_mmap(struct snd_soc_component *component,
				struct snd_compr_stream *stream,
				struct vm_area_struct *vma)
{
	struct snd_compr_runtime *runtime = stream->runtime;
	struct q6apm_dai_rtd *prtd = runtime->private_data;
	struct device *dev = component->dev;

	return dma_mmap_coherent(dev, vma, prtd->dma_buffer.area, prtd->dma_buffer.addr,
				 prtd->dma_buffer.bytes);
}

static int q6apm_compr_copy(struct snd_soc_component *component,
			    struct snd_compr_stream *stream, char __user *buf,
			    size_t count)
{
	struct snd_compr_runtime *runtime = stream->runtime;
	struct q6apm_dai_rtd *prtd = runtime->private_data;
	void *dstn;
	size_t copy;
	u32 wflags = 0;
	u32 app_pointer;
	uint64_t bytes_received;
	uint64_t temp_bytes_received;
	uint32_t bytes_to_write;
	uint64_t avail, bytes_in_flight = 0;

	bytes_received = prtd->bytes_received;
	temp_bytes_received = bytes_received;

	/**
	 * Make sure that next track data pointer is aligned at 32 bit boundary
	 * This is a Mandatory requirement from DSP data buffers alignment
	 */
	if (prtd->next_track) {
		bytes_received = ALIGN(prtd->bytes_received, prtd->pcm_count);
		temp_bytes_received = bytes_received;
	}

	app_pointer = do_div(temp_bytes_received, prtd->pcm_size);
	dstn = prtd->dma_buffer.area + app_pointer;

	if (count < prtd->pcm_size - app_pointer) {
		if (copy_from_user(dstn, buf, count))
			return -EFAULT;
	} else {
		copy = prtd->pcm_size - app_pointer;
		if (copy_from_user(dstn, buf, copy))
			return -EFAULT;
		if (copy_from_user(prtd->dma_buffer.area, buf + copy, count - copy))
			return -EFAULT;
	}

	guard(spinlock_irqsave)(&prtd->lock);
	bytes_in_flight = prtd->bytes_received - prtd->copied_total;

	if (prtd->next_track) {
		prtd->next_track = false;
		prtd->copied_total = ALIGN(prtd->copied_total, prtd->pcm_count);
		prtd->bytes_sent = ALIGN(prtd->bytes_sent, prtd->pcm_count);
	}

	prtd->bytes_received = bytes_received + count;

	/* Kick off the data to dsp if its starving!! */
	if (prtd->state == Q6APM_STREAM_RUNNING && (bytes_in_flight == 0)) {
		bytes_to_write = prtd->pcm_count;
		avail = prtd->bytes_received - prtd->bytes_sent;

		if (avail < prtd->pcm_count)
			bytes_to_write = avail;

		q6apm_write_async(prtd->graph, bytes_to_write, 0, 0, wflags);
		prtd->bytes_sent += bytes_to_write;
	}

	return count;
}

static const struct snd_compress_ops q6apm_dai_compress_ops = {
	.open		= q6apm_dai_compr_open,
	.free		= q6apm_dai_compr_free,
	.get_caps	= q6apm_dai_compr_get_caps,
	.get_codec_caps	= q6apm_dai_compr_get_codec_caps,
	.pointer	= q6apm_dai_compr_pointer,
	.trigger	= q6apm_dai_compr_trigger,
	.ack		= q6apm_dai_compr_ack,
	.set_params	= q6apm_dai_compr_set_params,
	.set_metadata	= q6apm_dai_compr_set_metadata,
	.mmap		= q6apm_dai_compr_mmap,
	.copy		= q6apm_compr_copy,
};

static const struct snd_soc_component_driver q6apm_fe_dai_component = {
	.name		= DRV_NAME,
	.open		= q6apm_dai_open,
	.close		= q6apm_dai_close,
	.prepare	= q6apm_dai_prepare,
	.pcm_new	= q6apm_dai_pcm_new,
	.pcm_free	= q6apm_dai_pcm_free,
	.hw_params	= q6apm_dai_hw_params,
	.pointer	= q6apm_dai_pointer,
	.trigger	= q6apm_dai_trigger,
	.ack		= q6apm_dai_ack,
	.ioctl		= q6apm_dai_ioctl,
	.compress_ops	= &q6apm_dai_compress_ops,
	.use_dai_pcm_id = true,
	.remove_order   = SND_SOC_COMP_ORDER_EARLY,
};

static int q6apm_dai_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *node = dev->of_node;
	struct q6apm *apm = dev_get_drvdata(dev->parent);
	struct q6apm_dai_data *pdata;
	struct of_phandle_args args;
	int rc;

	pdata = devm_kzalloc_obj(dev, *pdata);
	if (!pdata)
		return -ENOMEM;

	pdata->dev = dev;
	mutex_init(&pdata->scm_lock);

	rc = of_parse_phandle_with_fixed_args(node, "iommus", 1, 0, &args);
	if (rc < 0)
		pdata->sid = -1;
	else {
		pdata->sid = args.args[0] & SID_MASK_DEFAULT;
		of_node_put(args.np);
	}

	if (apm && apm->gdev &&
	    apm->gdev->domain_id == GPR_DOMAIN_ID_MODEM) {
		if (!qcom_scm_is_available())
			return -EPROBE_DEFER;

		if (pdata->sid >= 0) {
			dev_err(dev,
				"iommus and mDSP SCM path are mutually exclusive\n");
			return -EINVAL;
		}

		pdata->use_scm_assign = true;

		rc = devm_add_action_or_reset(dev, q6apm_dai_scm_cleanup,
					      pdata);
		if (rc)
			return rc;
	}

	if (pdata->use_scm_assign) {
		int mem_count;

		mem_count = of_count_phandle_with_args(node, "memory-region",
						       NULL);
		if (mem_count >= 1) {
			struct device_node *mem_node;
			struct reserved_mem *rmem;

			mem_node = of_parse_phandle(node, "memory-region", 0);
			rmem = of_reserved_mem_lookup(mem_node);
			of_node_put(mem_node);
			if (!rmem) {
				dev_err(dev,
					"memory-region[0]: lookup failed\n");
				return -ENODEV;
			}

			rc = q6apm_dai_scm_assign(pdata, rmem->base,
						  ALIGN(rmem->size, PAGE_SIZE));
			if (rc) {
				dev_err(dev,
					"SCM assign memory-region[0] failed: %d\n",
					rc);
				return rc;
			}
		}

		if (mem_count >= 2) {
			struct device_node *mem_node;
			struct reserved_mem *rmem;
			size_t per_stream;

			mem_node = of_parse_phandle(node, "memory-region", 1);
			rmem = of_reserved_mem_lookup(mem_node);
			of_node_put(mem_node);
			if (!rmem) {
				dev_err(dev,
					"memory-region[1]: lookup failed\n");
				return -ENODEV;
			}

			per_stream = rmem->size / Q6APM_POOL_MAX_STREAMS;
			if (per_stream <= POS_BUFFER_BYTES + PAGE_SIZE) {
				dev_err(dev,
					"reserved-memory pool too small: %pa bytes\n",
					&rmem->size);
				return -EINVAL;
			}

			/*
			 * Assign the whole pool to the consumer VMIDs once here,
			 * instead of per-stream in pcm_new()/compr_open(). Each
			 * qcom_scm_assign_mem() call consumes an entry in a small
			 * fixed-size TZ memory-protection table shared platform-wide;
			 * assigning per-stream-slice (up to Q6APM_POOL_MAX_STREAMS
			 * times) exhausts that table and hangs the SMC call.
			 */
			rc = q6apm_dai_scm_assign(pdata, rmem->base,
						  ALIGN(rmem->size, PAGE_SIZE));
			if (rc) {
				dev_err(dev,
					"SCM assign memory-region[1] failed: %d\n",
					rc);
				return rc;
			}

			rc = of_reserved_mem_device_init_by_idx(dev, node, 1);
			if (rc) {
				dev_err(dev,
					"reserved-memory pool init failed: %d\n",
					rc);
				return rc;
			}

			rc = devm_add_action_or_reset(dev,
						      q6apm_dai_reserved_mem_release,
						      dev);
			if (rc)
				return rc;

			pdata->reserved_buf_size =
				min_t(size_t,
				      per_stream - POS_BUFFER_BYTES - PAGE_SIZE,
				      BUFFER_BYTES_MAX);
			pdata->has_reserved_mem = true;
		}
	}

	dev_set_drvdata(dev, pdata);

	return devm_snd_soc_register_component(dev, &q6apm_fe_dai_component, NULL, 0);
}

#ifdef CONFIG_OF
static const struct of_device_id q6apm_dai_device_id[] = {
	{ .compatible = "qcom,q6apm-dais" },
	{},
};
MODULE_DEVICE_TABLE(of, q6apm_dai_device_id);
#endif

static struct platform_driver q6apm_dai_platform_driver = {
	.driver = {
		.name = "q6apm-dai",
		.of_match_table = of_match_ptr(q6apm_dai_device_id),
	},
	.probe = q6apm_dai_probe,
};
module_platform_driver(q6apm_dai_platform_driver);

MODULE_DESCRIPTION("Q6APM dai driver");
MODULE_LICENSE("GPL");
