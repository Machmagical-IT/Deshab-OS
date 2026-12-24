#include "kstd.h"
#include "audio.h"
#include "pci.h"
#include "timer.h"
#include "usermode.h"

/* Intel ICH AC'97 (QEMU: -device AC97).  The codec is configured through
   NAM (BAR0); PCM output uses the bus-master engine at NABM (BAR1). */
#define AC97_VENDOR 0x8086
#define AC97_DEVICE 0x2415

#define NAM_RESET       0x00
#define NAM_MASTER_VOL  0x02
#define NAM_PCM_VOL     0x18
#define NAM_POWER       0x26
#define NAM_PCM_RATE    0x2C
#define NAM_VENDOR1     0x7C
#define NAM_VENDOR2     0x7E

#define NABM_PO_BDBAR   0x10
#define NABM_PO_CIV     0x14
#define NABM_PO_LVI     0x15
#define NABM_PO_SR      0x16
#define NABM_PO_PICB    0x18
#define NABM_PO_CR      0x1B

static int nam_port, nabm_port, present, opened;
static int rate_hz = 44100, channels_n = 2, volume_pct = 100;
static uint8_t *dma_buf, *dma_bd;
static uint32_t dma_buf_phys, dma_bd_phys;
static uint32_t position_bytes;

static uint32_t pci_read(uint8_t slot, uint8_t fn, uint8_t off)
{
    return pci_cfg_read32(0, slot, fn, off);
}
static void pci_write(uint8_t slot, uint8_t fn, uint8_t off, uint32_t v)
{
    pci_cfg_write32(0, slot, fn, off, v);
}

int audio_init(void)
{
    present = 0;
    uint8_t bus, slot, fn;
    if (pci_find(AC97_VENDOR, AC97_DEVICE, &bus, &slot, &fn) != 0) {
        klog("audio: no AC'97 controller");
        return -1;
    }
    uint32_t cmd = pci_read(slot, fn, 0x04);
    pci_write(slot, fn, 0x04, cmd | 0x05u);       /* I/O + bus master */
    uint32_t bar0 = pci_read(slot, fn, 0x10);
    uint32_t bar1 = pci_read(slot, fn, 0x14);
    if (!(bar0 & 1u) || !(bar1 & 1u)) {
        klog("audio: AC'97 BARs are not I/O");
        return -1;
    }
    nam_port = (int)(bar0 & ~1u);
    nabm_port = (int)(bar1 & ~1u);

    outw((uint16_t)(nam_port + NAM_RESET), 0);
    timer_delay_ms(20);
    outw((uint16_t)(nam_port + NAM_POWER), 0);
    outw((uint16_t)(nam_port + NAM_MASTER_VOL), 0x0000);
    outw((uint16_t)(nam_port + NAM_PCM_VOL), 0x0000);
    outw((uint16_t)(nam_port + NAM_PCM_RATE), 44100);
    uint16_t vid1 = inw((uint16_t)(nam_port + NAM_VENDOR1));
    uint16_t vid2 = inw((uint16_t)(nam_port + NAM_VENDOR2));
    if (vid1 == 0xFFFFu && vid2 == 0xFFFFu) {
        klog("audio: AC'97 codec did not answer at %x", nam_port);
        return -1;
    }
    outb((uint16_t)(nabm_port + NABM_PO_CR), 0);
    outb((uint16_t)(nabm_port + NABM_PO_CR), 0x02);  /* reset bus master */
    timer_delay_ms(10);
    outb((uint16_t)(nabm_port + NABM_PO_CR), 0);
    present = 1;
    klog("audio: AC'97 nam=%x nabm=%x codec=%04x:%04x", nam_port, nabm_port, vid1, vid2);
    return 0;
}

int audio_present(void) { return present; }

int audio_info(os_audio_t *out)
{
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    out->present = (uint32_t)present;
    out->rate = (uint32_t)rate_hz;
    out->channels = (uint32_t)channels_n;
    out->bits = 16;
    out->volume = (uint32_t)volume_pct;
    out->state = (uint32_t)(opened ? 1 : 0);
    uint32_t denom = (uint32_t)(rate_hz * channels_n * 2);
    out->position_ms = (position_bytes / denom) * 1000u + (position_bytes % denom) * 1000u / denom;
    if (present) strcpy(out->backend, "Intel AC'97");
    else         strcpy(out->backend, "none");
    return 0;
}

static void bd_set(uint32_t addr, uint16_t len)
{
    *(uint32_t *)(dma_bd + 0) = addr;
    *(uint16_t *)(dma_bd + 4) = len;
    *(uint16_t *)(dma_bd + 6) = 0x8000;       /* IOC */
}

int audio_open(int rate, int channels)
{
    if (!present) return -1;
    if (rate < 8000 || rate > 48000) return -2;
    if (channels != 1 && channels != 2) return -2;
    rate_hz = rate;
    channels_n = channels;
    if (!dma_buf) {
        dma_buf = (uint8_t *)kmalloc(65536);
        dma_bd = (uint8_t *)kmalloc(16);
        if (!dma_buf || !dma_bd) {
            if (dma_buf) kfree(dma_buf);
            if (dma_bd) kfree(dma_bd);
            dma_buf = dma_bd = 0;
            return -3;
        }
        memset(dma_buf, 0, 65536);
        memset(dma_bd, 0, 16);
    }
    dma_buf_phys = (uint32_t)dma_buf;
    dma_bd_phys = (uint32_t)dma_bd;
    outw((uint16_t)(nam_port + NAM_PCM_RATE), (uint16_t)rate);
    outw((uint16_t)(nam_port + NAM_PCM_VOL), 0x0000);
    position_bytes = 0;
    opened = 1;
    return 0;
}

int audio_write(const void *pcm, uint32_t bytes)
{
    if (!present || !opened || !pcm || !bytes) return -1;
    if (bytes > 65536) bytes = 65536;
    if (!user_ptr_ok((uint32_t)pcm, bytes)) return -2;
    memcpy(dma_buf, pcm, bytes);
    outb((uint16_t)(nabm_port + NABM_PO_CR), 0);
    bd_set(dma_buf_phys, (uint16_t)bytes);
    outl((uint16_t)(nabm_port + NABM_PO_BDBAR), dma_bd_phys);
    outb((uint16_t)(nabm_port + NABM_PO_LVI), 0);
    outb((uint16_t)(nabm_port + NABM_PO_CR), 0x01);   /* RPBM */
    uint32_t denom = (uint32_t)(rate_hz * channels_n * 2);
    uint32_t ms = (bytes / denom) * 1000u + (bytes % denom) * 1000u / denom;
    timer_sleep_ms(ms + 15);
    outb((uint16_t)(nabm_port + NABM_PO_CR), 0);
    position_bytes += bytes;
    return 0;
}

int audio_close(void)
{
    if (!present) return -1;
    outb((uint16_t)(nabm_port + NABM_PO_CR), 0);
    opened = 0;
    return 0;
}

int audio_volume(int volume)
{
    if (!present) return -1;
    if (volume < 0) volume = 0;
    if (volume > 100) volume = 100;
    volume_pct = volume;
    int att = (100 - volume) * 31 / 100;
    outw((uint16_t)(nam_port + NAM_MASTER_VOL), (uint16_t)(att | (att << 8)));
    return volume;
}

int audio_position(void) {
    uint32_t denom = (uint32_t)(rate_hz * channels_n * 2);
    return (int)((position_bytes / denom) * 1000u + (position_bytes % denom) * 1000u / denom);
}
