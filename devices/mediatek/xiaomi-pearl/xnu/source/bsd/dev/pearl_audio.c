/* SPDX-License-Identifier: MIT */
/*
 * /dev/redwood-audio (alias /dev/pearl-audio): PCM for Pearl's speakers.
 *
 * Same contract as the xaga port's /dev/redwood-audio, so its RedwoodAudio
 * HAL plug-in can drive Pearl unchanged: write() takes interleaved signed
 * 16-bit little-endian stereo frames at 48 kHz and is paced in real time by
 * the sink (devices/mediatek/xiaomi-pearl/xnu_audio.c); every ioctl (xaga's
 * volume ioctl) is accepted and ignored because iOS already scales the PCM.
 * The nodes exist only with audio-probe=2 or 3. Until the speaker stage has
 * finished, writes are consumed and dropped so an early client never fails.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>

/* xnu_audio.c; keep in sync with application/include/lk/pearl_audio_probe.h */
extern int pearl_audio_sink_ready(void);
extern unsigned pearl_audio_sink_write(const short *pcm, unsigned frames,
    unsigned *wait_us);
extern void delay(int);
/* application/audio/pearl_audio_install.c */
extern void pearl_audio_hal_install(void);

void pearl_audio_devfs_init(void);

#define PEARL_AUDIO_FRAME_BYTES 4
#define PEARL_AUDIO_CHUNK_FRAMES 512    /* 2 KiB on the kernel stack */

static unsigned long long pearl_audio_dropped;

static int
pearl_audio_open(__unused dev_t dev, __unused int flags,
    __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
pearl_audio_close(__unused dev_t dev, __unused int flags,
    __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
pearl_audio_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	short pcm[PEARL_AUDIO_CHUNK_FRAMES * 2];
	int error = 0;

	while (uio_resid(uio) >= PEARL_AUDIO_FRAME_BYTES) {
		user_ssize_t bytes = uio_resid(uio);
		unsigned frames, done = 0;

		if (bytes > (user_ssize_t)sizeof(pcm)) {
			bytes = sizeof(pcm);
		}
		bytes -= bytes % PEARL_AUDIO_FRAME_BYTES;
		error = uiomove((caddr_t)pcm, (int)bytes, uio);
		if (error) {
			break;
		}
		frames = (unsigned)(bytes / PEARL_AUDIO_FRAME_BYTES);
		if (!pearl_audio_sink_ready()) {
			pearl_audio_dropped += frames;
			continue;
		}
		while (done < frames) {
			unsigned wait_us = 0;
			unsigned put = pearl_audio_sink_write(pcm + 2 * done,
			    frames - done, &wait_us);

			done += put;
			if (wait_us) {
				delay((int)wait_us);
			} else if (!put) {
				/* the sink refused without asking to wait */
				pearl_audio_dropped += frames - done;
				break;
			}
		}
	}
	return error;
}

static int
pearl_audio_ioctl(__unused dev_t dev, u_long cmd, __unused caddr_t data,
    __unused int flag, __unused struct proc *p)
{
	static int logged;

	if (!logged) {
		logged = 1;
		printf("YukinoXNU: AUD dev ioctl %08lx accepted; volume is in the PCM\n",
		    (unsigned long)cmd);
	}
	return 0;
}

static const struct cdevsw pearl_audio_cdevsw = {
	.d_open = pearl_audio_open,
	.d_close = pearl_audio_close,
	.d_read = eno_rdwrt,
	.d_write = pearl_audio_write,
	.d_ioctl = pearl_audio_ioctl,
	.d_stop = eno_stop,
	.d_reset = eno_reset,
	.d_select = eno_select,
	.d_mmap = eno_mmap,
	.d_strategy = eno_strat,
	.d_type = 0,
};

void
pearl_audio_devfs_init(void)
{
	uint32_t level = 0;
	void *redwood, *pearl;
	int major;

	if (!PE_parse_boot_argn("audio-probe", &level, sizeof(level)) ||
	    level < 2 || level > 3) {
		return;
	}
	major = cdevsw_add(-1, &pearl_audio_cdevsw);
	if (major < 0) {
		printf("YukinoXNU: AUD dev cdevsw_add failed (%d)\n", major);
		return;
	}
	redwood = devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT,
	    GID_WHEEL, 0666, "redwood-audio");
	pearl = devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT,
	    GID_WHEEL, 0666, "pearl-audio");
	printf("YukinoXNU: AUD dev major=%d /dev/redwood-audio=%d /dev/pearl-audio=%d\n",
	    major, redwood != NULL, pearl != NULL);
	/* Root is mounted and launchd has not started: mediaserverd will scan
	 * the HAL plug-in directory and find PearlAudio.driver. */
	pearl_audio_hal_install();
}
