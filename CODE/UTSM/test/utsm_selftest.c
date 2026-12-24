#include <utsm/utsm.h>
#include <utsm/pckc.h>
#include <utsm/crypto.h>
#include <utsm/dma.h>
#include <utsm/dkm.h>
#include <utsm/log.h>
#include <utsm/segment.h>
#include <utsm/arena.h>
#include <utsm/drr.h>
#include <utsm/sched_ext.h>
#include <utsm/panic.h>

int memcmp(const void *a, const void *b, usize len);
usize strlen(const char *s);

/* selftest 与 LAPIC/PIT tick 竞态：tick 在别的任务上唤醒 sleeper 时
 * 会向同一 runqueue 入队，破坏 pick_next 的确定性断言（偶发
 * block/wake FAIL → arch_halt_forever）。临界区内关中断。 */
static u64 selftest_irq_save(void) {
    u64 flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    return flags;
}

static void selftest_irq_restore(u64 flags) {
    __asm__ volatile("pushq %0; popfq" :: "r"(flags) : "memory");
}

int utsm_selftest_run(void) {
    log_info("[UTSM] selftest enter");

    /* 使用 utsm_init 登记的内核保留进程槽；临时栈对象无法通过属主校验。 */
    utsm_process_context *process = utsm_process_get(0);
    if (!process || process->state != UTSM_PROC_ACTIVE) {
        log_error("[UTSM] selftest: kernel process context missing");
        panic_full("TST-E01 SELFTEST CTX ALLOC FAILED",
                   "utsm_selftest: kernel process slot 0 is not active", 0);
        return UTSM_ERR_INVALID;
    }
    utsm_cap_selftest_set_owner(0);

    utsm_capability cap;
    int status = utsm_create_segment(process, UTSM_PAGE_SIZE, UTSM_SEG_F_READ | UTSM_SEG_F_WRITE | UTSM_SEG_F_STRONG_RECOVERY, &cap);
    if (status != UTSM_OK) {
        log_error("[UTSM] selftest create segment failed");
        panic_full("TST-E02 SELFTEST CREATE SEGMENT FAILED",
                   "utsm_selftest: create segment failed", 0);
        return status;
    }

    const char *message = "deshab utsm sealed memory selftest";
    u64 len = strlen(message) + 1;
    status = utsm_write(cap, 128, message, len);
    if (status != UTSM_OK) {
        log_error("[UTSM] selftest write failed");
        panic_full("TST-E03 SELFTEST WRITE FAILED",
                   "utsm_selftest: sealed write failed", 0);
        return status;
    }
    log_info("[UTSM] selftest write ok");

    utsm_segment_desc *desc = utsm_get_segment(cap.segment_slot);
    if (!desc) {
        panic_full("TST-E04 SELFTEST SEG DESC MISSING",
                   "utsm_selftest: segment desc lookup failed", 0);
        return UTSM_ERR_INVALID;
    }
    if (memcmp(desc->cipher_base + 128, message, len) == 0) {
        log_error("[UTSM] raw cipher equals plaintext");
        panic_full("TST-E05 SELFTEST CIPHER PLAINTEXT LEAK",
                   "utsm_selftest: raw cipher equals plaintext", 0);
        return UTSM_ERR_INVALID;
    }
    log_info("[UTSM] raw cipher check ok");

    char readback[64];
    status = utsm_read(cap, 128, readback, len);
    if (status != UTSM_OK) {
        log_error("[UTSM] selftest read failed");
        panic_full("TST-E06 SELFTEST READ FAILED",
                   "utsm_selftest: sealed read failed", 0);
        return status;
    }
    if (memcmp(readback, message, len) != 0) {
        log_error("[UTSM] selftest read mismatch");
        panic_full("TST-E07 SELFTEST READ MISMATCH",
                   "utsm_selftest: readback mismatch", 0);
        return UTSM_ERR_INVALID;
    }
    log_info("[UTSM] selftest read ok");

    /* ==== CAP-1: 句柄认证、属主、撤销、世代与边界负向测试 ==== */
    {
        utsm_process_context *other = utsm_process_alloc();
        if (!other) {
            panic_full("TST-E52 CAP OTHER PROCESS ALLOC FAILED",
                       "utsm_selftest: second process slot unavailable", 0);
            return UTSM_ERR_NO_MEMORY;
        }
        char negative_rb[64];
        utsm_capability forged;

#define CAP_EXPECT_FAIL(label, expr, expected) do {                         \
        int cap_rc = (expr);                                                \
        if (cap_rc != (expected)) {                                         \
            log_error("[CAP] negative test failed: " label);                \
            log_hex64("[CAP] rc=", (u64)(i64)cap_rc);                       \
            panic_full("TST-E53 CAP NEGATIVE TEST FAILED", label, 0);      \
            return UTSM_ERR_ACCESS;                                         \
        }                                                                   \
        log_info("[CAP] ok: " label);                                       \
    } while (0)

        forged = cap; forged.rights |= UTSM_RIGHT_DMA;
        CAP_EXPECT_FAIL("rights escalation", utsm_read(forged, 128, negative_rb, 8), UTSM_ERR_ACCESS);
        forged = cap; forged.owner_process_slot = other->process_slot;
        CAP_EXPECT_FAIL("owner tamper", utsm_read(forged, 128, negative_rb, 8), UTSM_ERR_ACCESS);
        forged = cap; forged.handle ^= 0x1000ULL;
        CAP_EXPECT_FAIL("handle tamper", utsm_read(forged, 128, negative_rb, 8), UTSM_ERR_ACCESS);
        forged = cap; forged.auth_tag ^= 1ULL;
        CAP_EXPECT_FAIL("tag tamper", utsm_read(forged, 128, negative_rb, 8), UTSM_ERR_ACCESS);
        forged = cap; forged.uuid_digest ^= 1ULL;
        CAP_EXPECT_FAIL("uuid tamper", utsm_read(forged, 128, negative_rb, 8), UTSM_ERR_ACCESS);
        forged = cap; forged.epoch ^= 1u;
        CAP_EXPECT_FAIL("unsigned epoch", utsm_read(forged, 128, negative_rb, 8), UTSM_ERR_ACCESS);

        utsm_cap_selftest_set_owner(other->process_slot);
        CAP_EXPECT_FAIL("cross process stolen cap", utsm_read(cap, 128, negative_rb, 8), UTSM_ERR_ACCESS);
        utsm_cap_selftest_set_owner(0xFFFFFFFEu);
        CAP_EXPECT_FAIL("NO_PROCESS cannot use ordinary cap",
                        utsm_read(cap, 128, negative_rb, 8), UTSM_ERR_ACCESS);
        utsm_cap_selftest_set_owner(0);

        CAP_EXPECT_FAIL("bounds", utsm_read(cap, desc->cipher_length, negative_rb, 8), UTSM_ERR_BOUNDS);
        forged = cap; forged.generation++;
        CAP_EXPECT_FAIL("unsigned generation", utsm_read(forged, 128, negative_rb, 8), UTSM_ERR_ACCESS);
        desc->generation++; /* 模拟段销毁/重建，cap 与表项仍是旧世代 */
        CAP_EXPECT_FAIL("stale generation", utsm_read(cap, 128, negative_rb, 8), UTSM_ERR_STALE_CAP);
        desc->generation--;

        utsm_capability revocation = cap;
        if (utsm_process_revoke_cap(process, revocation.handle) != UTSM_OK) {
            panic_full("TST-E54 CAP REVOKE FAILED", "kernel revoke returned error", 0);
            return UTSM_ERR_INVALID;
        }
        CAP_EXPECT_FAIL("revoked replay", utsm_read(revocation, 128, negative_rb, 8), UTSM_ERR_ACCESS);

        /* 后续 DRR 测试需要有效句柄：重新创建同尺寸独立段。 */
        status = utsm_create_segment(process, UTSM_PAGE_SIZE,
                                     UTSM_SEG_F_READ | UTSM_SEG_F_WRITE |
                                     UTSM_SEG_F_STRONG_RECOVERY, &cap);
        if (status != UTSM_OK) {
            panic_full("TST-E55 CAP REISSUE SEGMENT FAILED",
                       "could not create replacement capability segment", 0);
            return status;
        }
        desc = utsm_get_segment(cap.segment_slot);
        if (utsm_write(cap, 128, message, len) != UTSM_OK) {
            panic_full("TST-E55 CAP REISSUE WRITE FAILED",
                       "replacement segment write failed", 0);
            return UTSM_ERR_INVALID;
        }
        /* 任务引用生命周期：最后一个任务退出才撤销；重复 release 必须
         * 返回 STATE，且不得再次推进 epoch。 */
        {
            utsm_capability life_cap;
            char life_rb[8];
            if (utsm_process_task_acquire(other->process_slot) != UTSM_OK ||
                utsm_process_task_acquire(other->process_slot) != UTSM_OK) {
                panic_full("TST-E56 CAP TASK ACQUIRE FAILED", "two task refs", 0);
                return UTSM_ERR_STATE;
            }
            if (utsm_create_segment(other, UTSM_PAGE_SIZE,
                                    UTSM_SEG_F_READ | UTSM_SEG_F_WRITE,
                                    &life_cap) != UTSM_OK) {
                panic_full("TST-E56 CAP LIFE SEGMENT FAILED", "create segment", 0);
                return UTSM_ERR_NO_MEMORY;
            }
            utsm_cap_selftest_set_owner(other->process_slot);
            if (utsm_process_task_release(other->process_slot) != UTSM_OK ||
                utsm_read(life_cap, 0, life_rb, sizeof(life_rb)) != UTSM_OK) {
                panic_full("TST-E56 CAP EARLY REVOKE", "task ref remains", 0);
                return UTSM_ERR_ACCESS;
            }
            u64 epoch_before = other->crypto_epoch;
            if (utsm_process_task_release(other->process_slot) != UTSM_OK) {
                panic_full("TST-E56 CAP LAST RELEASE FAILED", "last task ref", 0);
                return UTSM_ERR_STATE;
            }
            CAP_EXPECT_FAIL("last task release revokes cap",
                            utsm_read(life_cap, 0, life_rb, sizeof(life_rb)),
                            UTSM_ERR_ACCESS);
            CAP_EXPECT_FAIL("duplicate task release",
                            utsm_process_task_release(other->process_slot),
                            UTSM_ERR_STATE);
            if (other->crypto_epoch != epoch_before + 1) {
                panic_full("TST-E56 CAP EPOCH DOUBLE ADVANCE",
                           "duplicate release changed epoch", 0);
                return UTSM_ERR_STATE;
            }
            utsm_cap_selftest_set_owner(0);
        }

        utsm_process_free(other);
        utsm_cap_selftest_clear_owner();
        log_info("[CAP] forgery/cross-owner/revoke/generation/bounds/lifecycle tests ok");
#undef CAP_EXPECT_FAIL
    }

    /* ==== U5: chacha20 KAT（RFC 8439 §2.4.2 官方向量）====
     * 历史注：FUCK 注释曾提"并行会话 chacha20 KAT 间歇 FAIL"——该测试
     * 从未合并进本树（幽灵缺陷）。本 KAT 为确定性官方向量，不依赖
     * 硬件/时钟/随机数，PASS/FAIL 完全可复现。期望值由
     * test/gen_chacha_kat.py 生成，并经 pycryptodome 独立对拍。 */
    {
#include "chacha_kat.inc"
        u8 ks[64];
        utsm_chacha20_block(kat_key, kat_nonce, kat_counter, ks);
        if (memcmp(ks, kat_expect, 64) != 0) {
            log_error("[UTSM] selftest chacha20 KAT FAIL (RFC 8439 §2.4.2)");
            panic_full("TST-E08 CHACHA20 KAT FAIL",
                       "utsm_selftest: chacha20 KAT mismatch (RFC 8439 2.4.2)", 0);
            return UTSM_ERR_INVALID;
        }
        log_info("[UTSM] selftest chacha20 KAT ok (RFC 8439 §2.4.2)");

        /* page MAC 确定性：同输入同 MAC、跨页不同 MAC */
        const u64 *rk = drr_get_root_key();
        u64 m1 = utsm_page_mac(rk, 0, 0, 0, desc->cipher_base);
        u64 m2 = utsm_page_mac(rk, 0, 0, 0, desc->cipher_base);
        u64 m3 = utsm_page_mac(rk, 0, 1, 0, desc->cipher_base);
        if (m1 != m2 || m1 == m3) {
            log_error("[UTSM] selftest page MAC determinism FAIL");
            panic_full("TST-E09 PAGE MAC DETERMINISM FAIL",
                       "utsm_selftest: page MAC determinism broken", 0);
            return UTSM_ERR_INVALID;
        }
        log_info("[UTSM] selftest page MAC determinism ok");

        /* ==== U3+: 封缄内存 .sealed 区 MAC 校验（UTSM-E03 路径自证） ==== */
        {
            extern void utsm_sealed_verify(void);
            utsm_sealed_verify();   /* 不符即 panic，返回即通过 */
            log_info("[UTSM] selftest sealed MAC verify ok");
        }
    }

    /* ==== U4: 密文页 dump —— 串口输出密文/明文 hex 对照 ==== */
    {
        int dst = utrw_debug_dump_page(cap.segment_slot, 0, 128);
        if (dst != UTSM_OK) {
            log_error("[UTSM] selftest cipher dump failed");
            panic_full("TST-E10 SELFTEST CIPHER DUMP FAILED",
                       "utsm_selftest: cipher page dump failed", 0);
            return dst;
        }
    }

    /* ==== U2: Slow Path 真分支（EPOCH 刷新 / KEY_MISS 重派生 / POISONED 拒绝） ==== */
    {
        /* 1) EPOCH 过期：伪造 stale cap（epoch=desc->key_epoch+1），slow path 应
         *    返回 OK 并回传刷新后的 cap，重试 read 应成功且内容一致 */
        utsm_capability stale = cap;
        stale.epoch = (u32)desc->key_epoch + 1;
        if (utsm_cap_selftest_sign(&stale) != UTSM_OK) {
            panic_full("TST-E11 SLOW EPOCH RECOVER FAILED",
                       "utsm_selftest: could not sign stale epoch fixture", 0);
            return UTSM_ERR_ACCESS;
        }
        utsm_capability refreshed = stale;
        status = utsm_slow_path(stale, UTSM_RIGHT_READ, 128, len,
                                UTSM_ERR_EPOCH, &refreshed);
        if (status != UTSM_OK) {
            log_error("[UTSM] selftest slow EPOCH recover failed");
            panic_full("TST-E11 SLOW EPOCH RECOVER FAILED",
                       "utsm_selftest: slow path EPOCH recovery failed", 0);
            return status;
        }
        char slow_rb[64];
        status = utsm_read(refreshed, 128, slow_rb, len);
        if (status != UTSM_OK || memcmp(slow_rb, message, len) != 0) {
            log_error("[UTSM] selftest slow EPOCH retry read failed");
            panic_full("TST-E12 SLOW EPOCH RETRY FAILED",
                       "utsm_selftest: read after EPOCH refresh failed", 0);
            return (status == UTSM_OK) ? UTSM_ERR_INVALID : status;
        }
        log_info("[UTSM] selftest slow EPOCH ok");

        /* 2) KEY_MISS：清掉该段 PCKC 缓存，slow path 重派生应返回 OK */
        utsm_pckc_invalidate_slot(cap.segment_slot);
        status = utsm_slow_path(refreshed, UTSM_RIGHT_READ, 128, len,
                                UTSM_ERR_KEY_MISS, 0);
        if (status != UTSM_OK) {
            log_error("[UTSM] selftest slow KEY_MISS recover failed");
            panic_full("TST-E13 SLOW KEY_MISS RECOVER FAILED",
                       "utsm_selftest: slow path KEY_MISS re-derive failed", 0);
            return status;
        }
        status = utsm_read(refreshed, 128, slow_rb, len);
        if (status != UTSM_OK || memcmp(slow_rb, message, len) != 0) {
            log_error("[UTSM] selftest slow KEY_MISS retry read failed");
            panic_full("TST-E14 SLOW KEY_MISS RETRY FAILED",
                       "utsm_selftest: read after KEY_MISS re-derive failed", 0);
            return (status == UTSM_OK) ? UTSM_ERR_INVALID : status;
        }
        log_info("[UTSM] selftest slow KEY_MISS ok");

        /* 3) POISONED：不可恢复，原样返回；DRR fault 留痕不重启
         *    （selftest 场景 drr_report_fault 只计数，无 reboot 语义） */
        status = utsm_slow_path(refreshed, UTSM_RIGHT_READ, 128, len,
                                UTSM_ERR_POISONED, 0);
        if (status != UTSM_ERR_POISONED) {
            log_error("[UTSM] selftest slow POISONED passthrough failed");
            panic_full("TST-E15 SLOW POISONED PASSTHROUGH FAILED",
                       "utsm_selftest: POISONED not passed through", 0);
            return UTSM_ERR_INVALID;
        }
        log_info("[UTSM] selftest slow POISONED ok");
    }

    /* ==== U3: @sealed 可选标记 —— unsealed 段明文直存（0 加解密开销） ==== */
    {
        utsm_capability ucap;
        status = utsm_create_segment(process, UTSM_PAGE_SIZE,
                                     UTSM_SEG_F_READ | UTSM_SEG_F_WRITE |
                                         UTSM_SEG_F_UNSEALED,
                                     &ucap);
        if (status != UTSM_OK) {
            log_error("[UTSM] selftest unsealed segment create failed");
            panic_full("TST-E16 UNSEALED SEGMENT CREATE FAILED",
                       "utsm_selftest: unsealed segment create failed", 0);
            return status;
        }
        const char *upl = "unsealed plain text 00";
        u64 ulen = strlen(upl) + 1;
        status = utsm_write(ucap, 128, upl, ulen);
        if (status != UTSM_OK) {
            log_error("[UTSM] selftest unsealed write failed");
            panic_full("TST-E17 UNSEALED WRITE FAILED",
                       "utsm_selftest: unsealed plain write failed", 0);
            return status;
        }
        utsm_segment_desc *udesc = utsm_get_segment(ucap.segment_slot);
        if (!udesc) {
            panic_full("TST-E18 UNSEALED DESC MISSING",
                       "utsm_selftest: unsealed segment desc lookup failed", 0);
            return UTSM_ERR_INVALID;
        }
        /* 明文直存：存储区内容必须与明文完全一致（0 开销的可观察证据） */
        if (memcmp(udesc->cipher_base + 128, upl, ulen) != 0) {
            log_error("[UTSM] selftest unsealed store not plaintext");
            panic_full("TST-E19 UNSEALED STORE NOT PLAINTEXT",
                       "utsm_selftest: unsealed storage differs from plaintext", 0);
            return UTSM_ERR_INVALID;
        }
        char urb[64];
        status = utsm_read(ucap, 128, urb, ulen);
        if (status != UTSM_OK || memcmp(urb, upl, ulen) != 0) {
            log_error("[UTSM] selftest unsealed read failed");
            panic_full("TST-E20 UNSEALED READ FAILED",
                       "utsm_selftest: unsealed readback mismatch", 0);
            return (status == UTSM_OK) ? UTSM_ERR_INVALID : status;
        }
        log_info("[UTSM] selftest unsealed segment ok (plain storage)");
    }

    /* ==== D3: 按名导出表（kapi）——按名取服务并调用 ==== */
    {
        const dkm_kernel_api *api = dkm_get_kernel_api();
        if (!api->kapi || api->kapi->magic != DKM_KAPI_MAGIC) {
            log_error("[UTSM] selftest kapi table missing");
            panic_full("TST-E21 KAPI TABLE MISSING",
                       "utsm_selftest: kapi export table missing or bad magic", 0);
            return UTSM_ERR_INVALID;
        }
        void *fn = 0;
        if (api->kapi->lookup("log.info", &fn) != 0) {
            log_error("[UTSM] selftest kapi lookup log.info failed");
            panic_full("TST-E22 KAPI LOOKUP LOG FAILED",
                       "utsm_selftest: kapi lookup log.info failed", 0);
            return UTSM_ERR_INVALID;
        }
        void (*klog)(const char *) = (void (*)(const char *))fn;
        klog("[UTSM] selftest kapi: log.info via export table");
        if (api->kapi->lookup("dma.alloc_pages", &fn) != 0) {
            log_error("[UTSM] selftest kapi lookup dma failed");
            panic_full("TST-E23 KAPI LOOKUP DMA FAILED",
                       "utsm_selftest: kapi lookup dma.alloc_pages failed", 0);
            return UTSM_ERR_INVALID;
        }
        int (*kalloc)(u64, u64, u64, dkm_dma_buffer *) = (int (*)(u64, u64, u64, dkm_dma_buffer *))fn;
        dkm_dma_buffer kbuf;
        if (kalloc(1, 4096, 0xFFFFFFFFULL, &kbuf) != 0 || !kbuf.virt) {
            log_error("[UTSM] selftest kapi dma alloc failed");
            panic_full("TST-E24 KAPI DMA ALLOC FAILED",
                       "utsm_selftest: kapi dma.alloc_pages call failed", 0);
            return UTSM_ERR_INVALID;
        }
        if (api->kapi->lookup("no.such.service", &fn) == 0) {
            log_error("[UTSM] selftest kapi negative lookup failed");
            panic_full("TST-E25 KAPI NEGATIVE LOOKUP FAILED",
                       "utsm_selftest: negative lookup unexpectedly succeeded", 0);
            return UTSM_ERR_INVALID;
        }
        log_hex64("[UTSM] selftest kapi entries=", api->kapi->count);
        log_info("[UTSM] selftest kapi ok");
    }

    /* ==== D6 万物互联：dkm_bus 双向服务总线 ====
     * 覆盖：表存在/magic、kern.* lookup 命中、probe 命中与缺席、
     * 内核侧非法注册（BUS-E01/E02 走 panic——selftest 只能验证合法路径，
     * 违规路径由负向测试专用构建验证）。 */
    {
        const dkm_kernel_api *api = dkm_get_kernel_api();
        if (!api->bus || api->bus->magic != DKM_BUS_MAGIC) {
            log_error("[UTSM] selftest bus table missing");
            panic_full("TST-E34 BUS TABLE MISSING",
                       "utsm_selftest: bus api missing or bad magic", 0);
            return UTSM_ERR_INVALID;
        }
        /* kern.* 播种命中：lookup（必存在语义） */
        void *fn = 0;
        u32 ver = 0;
        if (api->bus->lookup("kern.log.info", &fn, &ver) != 0 || !fn) {
            log_error("[UTSM] selftest bus kern.log.info lookup failed");
            panic_full("TST-E35 BUS KERN LOOKUP FAILED",
                       "utsm_selftest: bus lookup kern.log.info failed", 0);
            return UTSM_ERR_INVALID;
        }
        /* probe 命中（可选语义正例） */
        if (api->bus->probe("kern.block.read", &fn, &ver) != 0 || !fn) {
            log_error("[UTSM] selftest bus kern.block.read probe failed");
            panic_full("TST-E36 BUS KERN PROBE FAILED",
                       "utsm_selftest: bus probe kern.block.read failed", 0);
            return UTSM_ERR_INVALID;
        }
        /* probe 缺席（可选语义负例：返回 -1，不 panic） */
        if (api->bus->probe("srv.no.such.thing", &fn, &ver) == 0) {
            log_error("[UTSM] selftest bus probe negative failed");
            panic_full("TST-E37 BUS PROBE NEGATIVE FAILED",
                       "utsm_selftest: probe of absent service unexpectedly hit", 0);
            return UTSM_ERR_INVALID;
        }
        /* 服务数合理（P1 播种 22 条；后续 phase 只增不减） */
        if (api->bus->count() < 22) {
            log_error("[UTSM] selftest bus seed count too low");
            panic_full("TST-E38 BUS SEED COUNT LOW",
                       "utsm_selftest: bus seeded service count below minimum", 0);
            return UTSM_ERR_INVALID;
        }
        log_hex64("[UTSM] selftest bus services=", api->bus->count());
        log_info("[UTSM] selftest bus ok");
    }

    /* ==== SCHED-1: O(1) runqueue 语义（合成 TCB，协作式，无 tick） ==== */
    /* ==== SCHED-1 + SCHED-2: runqueue / block-wake（tick 竞态保护） ==== */
    {
        u64 st_flags = selftest_irq_save();
        int rq_rc = utsm_sched_selftest_runqueue();
        int bw_rc = (rq_rc == 0) ? utsm_sched_selftest_blockwake() : 0;
        selftest_irq_restore(st_flags);
        if (rq_rc != 0) {
            log_error("[SCHED] selftest: runqueue O(1) FAIL");
            panic_full("TST-E26 RUNQUEUE SELFTEST FAIL",
                       "utsm_selftest: O(1) runqueue semantics broken", 0);
            return UTSM_ERR_INVALID;
        }
        log_info("[SCHED] selftest: runqueue O(1) PASS");
        if (bw_rc != 0) {
            log_error("[SCHED] selftest: block/wake FAIL");
            panic_full("TST-E27 BLOCKWAKE SELFTEST FAIL",
                       "utsm_selftest: block/wake semantics broken", 0);
            return UTSM_ERR_INVALID;
        }
        log_info("[SCHED] selftest: block/wake PASS");
    }

    /* ==== DRR-0: CRC64 参考向量（CRC-64/XZ） ==== */
    {
        u64 kat = drr_crc64("123456789", 9);
        if (kat != 0x995DC9BBDF1939FAULL) {
            log_hex64("[DRR] crc64 kat=", kat);
            panic_full("TST-E45 DRR CRC64 KAT FAIL",
                       "utsm_selftest: CRC64 table/poly mismatch (expect 995DC9BBDF1939FA)", 0);
            return UTSM_ERR_INVALID;
        }
        log_info("[DRR] crc64 KAT ok");
    }

    /* ==== DRR-1: 真实脏页快照 + 页级回滚 ====
     * 写 P1 → 快照（捕获 P1 密文页）→ 写 P2 覆盖 → 回滚 → 读回 P1 */
    {
        const char *p1 = "P1-ROLLBACK-STATE-01";
        const char *p2 = "P2-OVERWRITE-STATE-0";
        u64 plen = strlen(p1) + 1;
        status = utsm_write(cap, 512, p1, plen);
        if (status != UTSM_OK) {
            log_error("[DRR] selftest P1 write failed");
            panic_full("TST-E28 DRR P1 WRITE FAILED",
                       "utsm_selftest: DRR pre-snapshot write failed", 0);
            return status;
        }
        int snap = drr_ckpt_snapshot_dirty();
        log_hex64("[DRR] ckpt snapshot pages=", (u64)(i64)snap);
        if (snap < 1) {
            log_error("[DRR] selftest snapshot failed");
            panic_full("TST-E29 DRR SNAPSHOT FAILED",
                       "utsm_selftest: dirty page snapshot failed", 0);
            return UTSM_ERR_INVALID;
        }
        drr_checkpoint_meta meta;
        if (drr_checkpoint_recover(&meta) != 0 || meta.type != DRR_CKPT_DIRTY_PAGE ||
            meta.dirty_page_count < 1) {
            log_error("[DRR] selftest meta verify failed");
            panic_full("TST-E30 DRR META VERIFY FAILED",
                       "utsm_selftest: checkpoint meta verify failed", 0);
            return UTSM_ERR_INVALID;
        }
        /* 最新槽必须被选中（而不是永远回退到旧槽） */
        {
            u32 cur_slot = drr_test_active_slot();
            u64 slot_seq = drr_test_slot_seq(cur_slot);
            if (meta.seq == 0 || meta.seq != slot_seq) {
                log_hex64("[DRR] meta seq=", meta.seq);
                log_hex64("[DRR] slot seq=", slot_seq);
                panic_full("TST-E46 DRR NEWEST SLOT NOT SELECTED",
                           "utsm_selftest: recover did not select the newest committed slot", 0);
                return UTSM_ERR_INVALID;
            }
            log_hex64("[DRR] active slot seq=", slot_seq);
        }
        status = utsm_write(cap, 512, p2, plen);
        if (status != UTSM_OK) {
            log_error("[DRR] selftest P2 write failed");
            panic_full("TST-E31 DRR P2 WRITE FAILED",
                       "utsm_selftest: DRR overwrite write failed", 0);
            return status;
        }
        int rb = drr_rollback_pages();
        log_hex64("[DRR] rollback pages=", (u64)(i64)rb);
        if (rb < 1) {
            log_error("[DRR] selftest rollback failed");
            panic_full("TST-E32 DRR ROLLBACK FAILED",
                       "utsm_selftest: page rollback failed", 0);
            return UTSM_ERR_INVALID;
        }
        status = utsm_read(cap, 512, readback, plen);
        if (status != UTSM_OK || memcmp(readback, p1, plen) != 0) {
            log_error("[DRR] rollback verify FAIL");
            panic_full("TST-E33 DRR ROLLBACK VERIFY FAIL",
                       "utsm_selftest: rollback verify mismatch", 0);
            return UTSM_ERR_INVALID;
        }
        log_info("[DRR] rollback verify ok");
    }

    /* ==== DRR-2: 看门狗判定（dry-run：reboot 关闭，仅验证日志路径） ==== */
    {
        drr_set_reboot_enabled(0);
        drr_watchdog_register(0xFFFFFEu, 2);
        drr_heartbeat_tick();
        drr_heartbeat_tick();
        drr_heartbeat_tick();       /* 3 ticks > timeout 2 → 触发 */
        drr_watchdog_check();       /* 期望 [DRR] FAULT: watchdog timeout */
        drr_watchdog_unregister(0xFFFFFEu);
        drr_set_reboot_enabled(1);
        log_info("[DRR] watchdog selftest done");
    }

    /* ==== DRR-3: segment 级回滚（R4） ====
     * 写 V1 → 快照 → 写 V2 覆盖 → 按段回滚 → 读回 V1
     * （真 chacha20 解密 + keyed BLAKE2b 页 MAC 校验路径） */
    {
        const char *v1 = "SEG-ROLLBACK-V1-STATE";
        const char *v2 = "SEG-OVERWRIT-V2-STATE";
        u64 vlen = strlen(v1) + 1;
        status = utsm_write(cap, 512, v1, vlen);
        if (status != UTSM_OK) {
            log_error("[DRR] selftest seg V1 write failed");
            panic_full("TST-E39 SEGMENT ROLLBACK FAILED",
                       "utsm_selftest: segment rollback pre write failed", 0);
            return status;
        }
        int snap = drr_ckpt_snapshot_dirty();
        if (snap < 1) {
            log_error("[DRR] selftest seg snapshot failed");
            panic_full("TST-E39 SEGMENT ROLLBACK FAILED",
                       "utsm_selftest: segment rollback snapshot failed", 0);
            return UTSM_ERR_INVALID;
        }
        status = utsm_write(cap, 512, v2, vlen);
        if (status != UTSM_OK) {
            log_error("[DRR] selftest seg V2 write failed");
            panic_full("TST-E39 SEGMENT ROLLBACK FAILED",
                       "utsm_selftest: segment rollback overwrite failed", 0);
            return status;
        }
        int rb = drr_rollback_segment(cap.segment_slot);
        log_hex64("[DRR] segment rollback pages=", (u64)(i64)rb);
        if (rb < 1) {
            log_error("[DRR] selftest segment rollback failed");
            panic_full("TST-E39 SEGMENT ROLLBACK FAILED",
                       "utsm_selftest: segment-level rollback failed", 0);
            return UTSM_ERR_INVALID;
        }
        status = utsm_read(cap, 512, readback, vlen);
        if (status != UTSM_OK || memcmp(readback, v1, vlen) != 0) {
            log_error("[DRR] segment rollback verify FAIL");
            panic_full("TST-E40 SEGMENT ROLLBACK VERIFY FAIL",
                       "utsm_selftest: segment rollback verify mismatch", 0);
            return UTSM_ERR_INVALID;
        }
        log_info("[DRR] segment rollback verify ok");
    }

    /* ==== DRR-4: system 级回滚 + A/B 槽破坏 fallback（R4 硬验收） ====
     * 两次快照（A/B 各一）→ V5 覆盖（未入快照）→ 破坏 active 槽 CRC
     * → recover 走 fallback 旧槽 → system 级全量回滚 → 读回 V4
     * → 再写读证明系统继续跑 */
    {
        const char *v3 = "SYS-ROLLBACK-V3-STATE";
        const char *v4 = "SYS-ROLLBACK-V4-STATE";
        const char *v5 = "SYS-OVERWRIT-V5-STATE";
        const char *v6 = "SYS-LIVENESS-V6-STATE";
        u64 vlen = strlen(v3) + 1;
        status = utsm_write(cap, 512, v3, vlen);
        if (status != UTSM_OK) {
            panic_full("TST-E42 SYSTEM ROLLBACK FAILED",
                       "utsm_selftest: system rollback V3 write failed", 0);
            return status;
        }
        if (drr_ckpt_snapshot_dirty() < 1) {   /* 快照 1（写 inactive 槽） */
            panic_full("TST-E42 SYSTEM ROLLBACK FAILED",
                       "utsm_selftest: system rollback snapshot 1 failed", 0);
            return UTSM_ERR_INVALID;
        }
        status = utsm_write(cap, 512, v4, vlen);
        if (status != UTSM_OK) {
            panic_full("TST-E42 SYSTEM ROLLBACK FAILED",
                       "utsm_selftest: system rollback V4 write failed", 0);
            return status;
        }
        if (drr_ckpt_snapshot_dirty() < 1) {   /* 快照 2（写另一槽并切换） */
            panic_full("TST-E42 SYSTEM ROLLBACK FAILED",
                       "utsm_selftest: system rollback snapshot 2 failed", 0);
            return UTSM_ERR_INVALID;
        }
        status = utsm_write(cap, 512, v5, vlen);   /* 覆盖，不入快照 */
        if (status != UTSM_OK) {
            panic_full("TST-E42 SYSTEM ROLLBACK FAILED",
                       "utsm_selftest: system rollback V5 write failed", 0);
            return status;
        }
        /* 人为破坏 active 槽 → recover 必须 fallback 到旧稳定点 */
        u32 active = drr_test_active_slot();
        drr_test_corrupt_slot(active);
        drr_checkpoint_meta meta;
        if (drr_checkpoint_recover(&meta) != 0) {
            log_error("[DRR] selftest AB fallback failed");
            panic_full("TST-E41 AB FALLBACK FAILED",
                       "utsm_selftest: A/B fallback to old stable slot failed", 0);
            return UTSM_ERR_INVALID;
        }
        /* 元数据 fallback 成功，但旧槽与数据区代际不同：必须拒绝恢复。
         * 关闭复位（dry-run），断言返回 -5 且内存未被改写。 */
        drr_set_reboot_enabled(0);
        int rb = drr_rollback_system();
        log_hex64("[DRR] stale system rollback rc=", (u64)(i64)rb);
        if (rb != -5) {
            drr_set_reboot_enabled(1);
            log_error("[DRR] stale snapshot accepted");
            panic_full("TST-E47 DRR STALE SNAPSHOT ACCEPTED",
                       "utsm_selftest: inconsistent metadata/region must be rejected with -5", 0);
            return UTSM_ERR_INVALID;
        }
        status = utsm_read(cap, 512, readback, vlen);
        if (status != UTSM_OK || memcmp(readback, v5, vlen) != 0) {
            drr_set_reboot_enabled(1);
            log_error("[DRR] stale rollback wrote memory");
            panic_full("TST-E47 DRR STALE SNAPSHOT ACCEPTED",
                       "utsm_selftest: stale rollback must not modify pages", 0);
            return UTSM_ERR_INVALID;
        }
        /* 重新快照让槽与数据区同代际，正常路径恢复 V5 */
        if (drr_ckpt_snapshot_dirty() < 1) {
            drr_set_reboot_enabled(1);
            panic_full("TST-E42 SYSTEM ROLLBACK FAILED",
                       "utsm_selftest: system rollback realign snapshot failed", 0);
            return UTSM_ERR_INVALID;
        }
        rb = drr_rollback_system();
        log_hex64("[DRR] system rollback pages=", (u64)(i64)rb);
        if (rb < 1) {
            drr_set_reboot_enabled(1);
            log_error("[DRR] selftest system rollback failed");
            panic_full("TST-E42 SYSTEM ROLLBACK FAILED",
                       "utsm_selftest: system-level rollback failed", 0);
            return UTSM_ERR_INVALID;
        }
        status = utsm_read(cap, 512, readback, vlen);
        if (status != UTSM_OK || memcmp(readback, v5, vlen) != 0) {
            drr_set_reboot_enabled(1);
            log_error("[DRR] system rollback verify FAIL");
            panic_full("TST-E43 SYSTEM ROLLBACK VERIFY FAIL",
                       "utsm_selftest: system rollback verify mismatch", 0);
            return UTSM_ERR_INVALID;
        }
        /* 系统继续跑：回滚后正常写读 */
        status = utsm_write(cap, 512, v6, vlen);
        if (status != UTSM_OK) {
            drr_set_reboot_enabled(1);
            panic_full("TST-E44 POST-ROLLBACK LIVENESS FAIL",
                       "utsm_selftest: post-rollback write failed", 0);
            return status;
        }
        status = utsm_read(cap, 512, readback, vlen);
        if (status != UTSM_OK || memcmp(readback, v6, vlen) != 0) {
            drr_set_reboot_enabled(1);
            log_error("[DRR] post-rollback liveness FAIL");
            panic_full("TST-E44 POST-ROLLBACK LIVENESS FAIL",
                       "utsm_selftest: post-rollback readback mismatch", 0);
            return UTSM_ERR_INVALID;
        }
        drr_set_reboot_enabled(1);
        log_info("[DRR] stale snapshot rejected on fallback");
        log_info("[DRR] system rollback verify ok");
        log_info("[DRR] post-rollback liveness ok");
    }

    /* ==== DRR-5: 槽元数据与快照区代际不一致必须拒绝 ====
     * 单快照区下，旧槽元数据不能安全回滚新数据区；rollback 必须返回 -2
     * 且不写任何页，随后用新快照把槽与数据区重新对齐。 */
    {
        const char *w5 = "DRR5-REGION-GEN-STATE";
        u64 wlen = strlen(w5) + 1;
        status = utsm_write(cap, 512, w5, wlen);
        if (status != UTSM_OK) {
            panic_full("TST-E47 DRR STALE SNAPSHOT ACCEPTED",
                       "utsm_selftest: DRR-5 pre write failed", 0);
            return status;
        }
        if (drr_ckpt_snapshot_dirty() < 1) {
            panic_full("TST-E47 DRR STALE SNAPSHOT ACCEPTED",
                       "utsm_selftest: DRR-5 snapshot failed", 0);
            return UTSM_ERR_INVALID;
        }
        drr_test_bump_region_gen();       /* 制造 generation 不一致 */
        int rb = drr_rollback_pages();
        if (rb != -2) {
            log_hex64("[DRR] stale rollback rc=", (u64)(i64)rb);
            panic_full("TST-E47 DRR STALE SNAPSHOT ACCEPTED",
                       "utsm_selftest: generation mismatch must be rejected with -2", 0);
            return UTSM_ERR_INVALID;
        }
        status = utsm_read(cap, 512, readback, wlen);
        if (status != UTSM_OK || memcmp(readback, w5, wlen) != 0) {
            panic_full("TST-E47 DRR STALE SNAPSHOT ACCEPTED",
                       "utsm_selftest: stale rollback must not modify pages", 0);
            return UTSM_ERR_INVALID;
        }
        /* 新快照覆盖区域头，槽与数据区重新同代际 */
        if (drr_ckpt_snapshot_dirty() < 0) {
            panic_full("TST-E47 DRR STALE SNAPSHOT ACCEPTED",
                       "utsm_selftest: DRR-5 realign snapshot failed", 0);
            return UTSM_ERR_INVALID;
        }
        log_info("[DRR] stale snapshot rejected");
    }

    /* ==== SMP-1（R5）：双 CPU 并发 + 1000 帧无双重执行 ====
     * 单核（MADT 只报 1 个 CPU）属设计内回退，utsm_sched_selftest_smp
     * 内部打印 skipped 并返回 0。 */
    {
        extern int utsm_sched_selftest_smp(void);
        int s = utsm_sched_selftest_smp();
        if (s != 0) {
            log_hex64("[SCHED] smp selftest rc=", (u64)(i64)s);
            panic_full("TST-E51 SMP SELFTEST FAILED",
                       "utsm_selftest: smp selftest returned non-zero", 0);
            return UTSM_ERR_INVALID;
        }
    }

    return UTSM_OK;
}
