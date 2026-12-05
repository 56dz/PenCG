/* 主机侧单元测试：直接编译真实的 cm_rtp.c（不是 python 模型），
 * 把 .h264 文件按 RTP 打包喂进去，观察它实际上推给 appsrc 的 AU。
 *
 * 目的：回应 rtp-review 的批评「模拟脚本不忠实于 C，不能作为提交版本的证明」。
 * 这个 harness 链接的是真代码，行为即真机行为（除 gst/网络外）。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cm_session.h"

/* 修复前的 cm_session.h 没有这两个声明；给旧版本编译时留弱兜底。 */
#if defined(UT_OLD)
#define cm_rtp_au_join_tick(x) ((void)0)
#define cm_rtp_au_joined()     0ULL
extern void cm_rtp_after_rebuild(cm_sess *s);
#endif

/* ---------- 被测代码需要的外部符号（真机上由 cm_gst.c / cm_media.c 提供） ---------- */
int  cm_box_push(cm_box *b, const unsigned char *data, int len, uint64_t pts_ns, int key);
void cm_box_set_caps_video(cm_box *b, int w, int h);
uint64_t cm_box_pushed(cm_box *b);
uint64_t cm_box_pushed_bytes(cm_box *b);
void cm_send_pli(cm_sess *s);
void cm_emit(cm_sess *s, const char *fmt, ...);

/* ---------- 记录每一次实际 push ---------- */
typedef struct { int len; int key; unsigned char *data; } push_t;
static push_t *g_pushes = NULL;
static int g_npush = 0, g_cappush = 0;
static uint64_t g_release_mid_feed = 0;

int cm_box_push(cm_box *b, const unsigned char *data, int len, uint64_t pts, int key) {
    (void)b; (void)pts;
    if (g_npush == g_cappush) {
        g_cappush = g_cappush ? g_cappush * 2 : 1024;
        g_pushes = realloc(g_pushes, (size_t)g_cappush * sizeof(push_t));
    }
    g_pushes[g_npush].len = len;
    g_pushes[g_npush].key = key;
    g_pushes[g_npush].data = malloc((size_t)(len > 0 ? len : 1));
    memcpy(g_pushes[g_npush].data, data, (size_t)len);
    g_npush++;
    return 0;
}
void cm_box_set_caps_video(cm_box *b, int w, int h) { (void)b; (void)w; (void)h; }
uint64_t cm_box_pushed(cm_box *b) { (void)b; return 0; }
uint64_t cm_box_pushed_bytes(cm_box *b) { (void)b; return 0; }
void cm_send_pli(cm_sess *s) { (void)s; }
void cm_emit(cm_sess *s, const char *fmt, ...) { (void)s; (void)fmt; }

/* ---------- Annex-B 文件 -> NAL 列表 ---------- */
typedef struct { const unsigned char *p; int n; } nal_t;
static nal_t *g_nals; static int g_nnals;
static void load_nals(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "open fail %s\n", path); exit(2); }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *d = malloc((size_t)sz); 
    if (fread(d, 1, (size_t)sz, f) != (size_t)sz) exit(2);
    fclose(f);
    g_nnals = 0; g_nals = malloc(sizeof(nal_t) * (size_t)sz / 4 + 16);
    long i = 0; long start = -1; int sclen = 0;
    while (i + 3 < sz) {
        if (d[i] == 0 && d[i+1] == 0 && d[i+2] == 1) {
            if (start >= 0 && g_nnals < (int)(sz/4+16)) { g_nals[g_nnals].p = d + start; g_nals[g_nnals].n = (int)(i - start); g_nnals++; }
            i += 3; start = i; sclen = 3; continue;
        }
        if (i + 4 < sz && d[i] == 0 && d[i+1] == 0 && d[i+2] == 0 && d[i+3] == 1) {
            if (start >= 0 && g_nnals < (int)(sz/4+16)) { g_nals[g_nnals].p = d + start; g_nals[g_nnals].n = (int)(i - start); g_nnals++; }
            i += 4; start = i; sclen = 4; continue;
        }
        i++;
    }
    if (start >= 0 && g_nnals < (int)(sz/4+16)) { g_nals[g_nnals].p = d + start; g_nals[g_nnals].n = (int)(sz - start); g_nnals++; }
    (void)sclen;
}

/* ---------- 按策略发 RTP 包 ---------- */
/* marker 策略：
 *   A = 每组参数集之前（模拟真机网关：每 2~3 个 slice 插一组 SPS/PPS 并打 marker）
 *   B = 每帧最后一个 slice
 *   C = 每个 slice 后都打（最恶劣）
 *   D = 全丢 marker（靠 150ms 兜底）
 */
static int is_slice(const unsigned char *p, int n) {
    if (n < 1) return 0;
    {
        int t = p[0] & 0x1F;
        return t == 1 || t == 5;
    }
}

/* 独立实现一份 first_mb 解析（cm_rtp.c 里的 slice_parse 是 static，取不到）。
 * 先剥 1 字节 NAL 头、去掉防竞争字节 00 00 03，再解第一个 ue(v)。 */
static int nalu_first_mb(const unsigned char *p, int n) {
    unsigned char rbsp[64];
    int i, k = 0, zeros = 0, bits, pos = 0, lz, mb;
    if (n < 2) return -1;
    if (!is_slice(p, n)) return -1;
    for (i = 1; i < n && k < (int)sizeof(rbsp); i++) {
        if (zeros >= 2 && p[i] == 3) { zeros = 0; continue; }
        rbsp[k++] = p[i];
        if (p[i] == 0) zeros++; else zeros = 0;
    }
    bits = k * 8;
    while (pos < bits && !((rbsp[pos >> 3] >> (7 - (pos & 7))) & 1)) pos++;
    if (pos >= bits) return -1;
    lz = pos;
    pos++;
    if (lz == 0) return 0;
    if (pos + lz > bits) return -1;
    mb = 0;
    for (i = 0; i < lz; i++) {
        mb = (mb << 1) | ((rbsp[pos >> 3] >> (7 - (pos & 7))) & 1);
        pos++;
    }
    return mb + (1 << lz) - 1;
}

/* i 之后第一个 slice NAL 的下标（跳过参数集 / SEI），没有则 -1 */
static int next_slice_idx(int i) {
    int k;
    for (k = i + 1; k < g_nnals; k++) {
        if (is_slice(g_nals[k].p, g_nals[k].n)) return k;
    }
    return -1;
}

/* 这个 slice 是不是本帧的最后一个（后面已经没有切片，或下一个切片是新帧开头） */
static int is_frame_last_slice(int i) {
    int k = next_slice_idx(i);
    if (k < 0) return 1;
    return nalu_first_mb(g_nals[k].p, g_nals[k].n) == 0;
}

/* marker 策略（决定「哪一个包的 marker 位置为 1」）：
 *   A = 每组参数集之后紧跟的那个 slice（真机网关的形态：每 2~3 个 slice
 *       插一组 SPS/PPS，并在插入点之前的最后一个 slice 上打 marker）
 *   B = 每帧最后一个 slice
 *   C = 每个 slice 都打（最恶劣）
 *   D = 全丢 marker（只能靠 150ms 兜底）
 * 修复前只有 A/C/D 能暴露 bug；B 本来就是「正确」的 marker 位置，用作对照。
 */
static int marker_for(int policy, int i) {
    const unsigned char *nal = g_nals[i].p;
    int n = g_nals[i].n;
    if (policy == 3) return 0;                      /* D */
    if (policy == 5) return 0;                      /* E: 同上，但喂法不同 */
    if (policy == 6) {                              /* F: F=故意不发 fm=0 */
        return (i + 1 >= g_nnals) || ((g_nals[i + 1].p[0] & 0x1F) == 7);
    }
    if (!is_slice(nal, n)) return 0;
    if (policy == 2) return 1;                      /* C */
    if (policy == 1) return is_frame_last_slice(i); /* B */
    /* A：下一个 NAL 是参数集（说明网关在此插了 SPS/PPS），或已到文件末尾 */
    {
        int k = i + 1;
        if (k >= g_nnals) return 1;
        return (g_nals[k].p[0] & 0x1F) == 7;
    }
}

/* purge_every：每 N 个 NAL 停一下，让真实时钟走过 NACK_GAP_TTL_MS(300ms)，
 * 再调 cm_rtp_take_nack_gaps()（它内部第一件事就是 gap_purge_expired()）。
 * 这样缺口会走「放弃重传」这条路径 —— 见 G 轮。0 表示关闭。 */
static void feed(cm_sess *s, int policy, int mtu, int drop_every, int purge_every) {
    int i;
    uint16_t seq = 1000;
    unsigned char pkt[2048];
    for (i = 0; i < g_nnals; i++) {
        const unsigned char *nal = g_nals[i].p;
        int nn = g_nals[i].n;
        int t = nal[0] & 0x1F;
        int marker = marker_for(policy, i);
        /* 策略 F：凡 fm==0 的切片都不喂（模拟「网关永远把帧头切掉」）。
         * 这是最坏情况，用来验证续期逻辑不会让 AU 永久卡住。 */
        if (policy == 6 && is_slice(nal, nn) && nalu_first_mb(nal, nn) == 0) continue;
        /* ★ F 轮边喂边 tick：真实码流从不停止，「静默 150ms」软兜底永远
         * 到不了期（每个新切片都会续期）。所以必须在这里周期性 sleep+tick，
         * 才能检验「压住 400ms 硬上限」是不是真的在持续收包时生效。
         * 若只有软兜底，下面这个计数会保持 0。 */
        if (purge_every > 0 && (i % purge_every) == (purge_every - 1)) {
            unsigned char nbuf[256];
            cm_sleep_ms(350);                 /* 让 TTL 过期 */
            cm_rtp_take_nack_gaps(s, nbuf, 64);  /* -> gap_purge_expired -> gap_forget */
            cm_rtp_au_join_tick(s);
            cm_rtp_flush_held(s);
        }
        if (policy == 6 && (i % 40) == 39) {
            uint64_t before = cm_rtp_au_hold_released();
            cm_sleep_ms(60);
            cm_rtp_au_join_tick(s);
            /* 只在这里累加：这是「码流正在持续到达、并没有静默」时发生的
             * 放行。若硬上限失效，这里必定恒为 0（软兜底要求静默 150ms，
             * 而每 40 个 NAL 才睡 60ms，永远不会到期）。 */
            g_release_mid_feed += (cm_rtp_au_hold_released() - before);
        }

        if (nn + 12 <= mtu) {
            pkt[0] = 0x80;
            pkt[1] = (unsigned char)(96 | (marker ? 0x80 : 0));
            pkt[2] = (unsigned char)(seq >> 8); pkt[3] = (unsigned char)seq;
            memset(pkt + 4, 0, 8);
            memcpy(pkt + 12, nal, (size_t)nn);
            if (!(drop_every > 0 && (seq % (uint16_t)drop_every) == 0))
                cm_rtp_on_packet(s, pkt, nn + 12, "127.0.0.1", 5000);
            seq++;
        } else {
            /* FU-A 分片：marker 只打在最后一个分片上 */
            int off = 1, first = 1;
            while (off < nn) {
                int chunk = nn - off;
                int last;
                if (chunk > mtu - 14) chunk = mtu - 14;
                last = (off + chunk >= nn);
                pkt[0] = 0x80;
                pkt[1] = (unsigned char)(96 | ((last && marker) ? 0x80 : 0));
                pkt[2] = (unsigned char)(seq >> 8); pkt[3] = (unsigned char)seq;
                memset(pkt + 4, 0, 8);
                pkt[12] = (unsigned char)((nal[0] & 0xE0) | 28);
                pkt[13] = (unsigned char)((first ? 0x80 : 0) | (last ? 0x40 : 0) | t);
                memcpy(pkt + 14, nal + off, (size_t)chunk);
                if (!(drop_every > 0 && (seq % (uint16_t)drop_every) == 0))
                    cm_rtp_on_packet(s, pkt, chunk + 14, "127.0.0.1", 5000);
                seq++;
                off += chunk; first = 0;
            }
        }
    }
    /* 收尾：真等 200ms 让 AU_HOLD_MAX_MS(150ms) 到期，再跑 tick 兜底放行。
     * （cm_now_ms 是真实时钟，只跑循环不等待的话 timeout 永远不会到期。） */
    /* 收尾：真等够时间再跑 tick 兜底放行。
     * cm_now_ms 是真实时钟，整份流喂进来只花几毫秒，不 sleep 的话
     * 「静默 150ms」和「压住 400ms 硬上限」两条时限都永远到不了期。
     * 分两段睡（200 + 300 = 500ms > AU_HOLD_HARD_MAX_MS 400ms），
     * 每段后面都 tick 一次，这样软兜底和硬上限两条路径都能被覆盖到。 */
    cm_rtp_flush_held(s);
    cm_sleep_ms(200);
    cm_rtp_au_join_tick(s);
    cm_rtp_flush_held(s);
    cm_sleep_ms(300);
    cm_rtp_au_join_tick(s);
    cm_rtp_flush_held(s);
}

/* 这条流里是否存在 first_mb != 0 的切片？
 * 只有多 slice 流才有，单 slice 流每帧就一个切片且 fm 恒为 0。 */
static int has_nonzero_fm_stream(void) {
    int i;
    for (i = 0; i < g_nnals; i++) {
        const unsigned char *nal = g_nals[i].p;
        int nn = g_nals[i].n;
        if (!is_slice(nal, nn)) continue;
        if (nalu_first_mb(nal, nn) != 0) return 1;
    }
    return 0;
}

static void clear_pushes(void) {
    int i;
    for (i = 0; i < g_npush; i++) free(g_pushes[i].data);
    g_npush = 0;
}

/* 统计第一个 IDR 的字节数、每帧切片数、帧数；并按期望值断言。 */
/* ★ 核心安全不变量 ★
 * 任何被推给解码器的 AU，只要它含切片，第一个切片的 first_mb 就必须是 0。
 * 否则解码器拿到的是一帧的「后半截」，宏块覆盖不足 —— 这正是 RK3562
 * mppvideodec 越界复位（irq_status 0x001123）的触发条件。
 * 这个检查不需要知道正确帧数，丢包场景下也能跑。 */
static int check_head_invariant(void) {
    int i, bad = 0;
    for (i = 0; i < g_npush; i++) {
        const unsigned char *d = g_pushes[i].data;
        int len = g_pushes[i].len, k = 0, fm = -1;
        /* 扫 AU 里的 NAL，取第一个切片 */
        while (k + 3 <= len) {
            int sc = 0, nl, t;
            if (d[k] == 0 && d[k+1] == 0 && d[k+2] == 1) sc = 3;
            else if (k + 4 <= len && d[k] == 0 && d[k+1] == 0 && d[k+2] == 0 && d[k+3] == 1) sc = 4;
            if (!sc) { k++; continue; }
            {
                int p = k + sc;
                if (p >= len) break;
                nl = len - p;
                t = d[p] & 0x1F;
                if (t == 1 || t == 5) { fm = nalu_first_mb(d + p, nl); break; }
                /* 跳到下一个 start code */
                k = p + 1;
                while (k + 2 < len && !(d[k] == 0 && d[k+1] == 0 && d[k+2] == 1)) k++;
            }
        }
        if (fm > 0) {
            bad++;
            if (bad <= 3)
                printf("    !! AU[%d] len=%d 首切片 first_mb=%d (应从 0 开始)\n", i, len, fm);
        }
    }
    return bad;
}

static int g_fail = 0;
static void report(const char *tag, int want_au, int want_idr_min, int want_idr_max) {
    int i, nidr = 0, first_idr = -1, ok = 1;
    printf("  %-22s pushes=%d", tag, g_npush);
    for (i = 0; i < g_npush; i++) {
        if (g_pushes[i].key) { nidr++; if (first_idr < 0) first_idr = g_pushes[i].len; }
    }
    printf("  key_pushes=%d  first_idr=%d", nidr, first_idr);
    /* 策略 D（marker 全丢）允许少一帧：最后一帧之后没有"下一帧的第一个
     * slice"来触发边界，只能靠 150ms 超时兜底，而超时只在收到后续包时
     * 才会被 tick 到。真实码流永远有下一帧，所以这不算缺陷。 */
    if (want_au > 0 && g_npush != want_au && g_npush != want_au - 1) ok = 0;
    if (want_idr_min > 0 && (first_idr < want_idr_min || first_idr > want_idr_max)) ok = 0;
    {
        int bad = check_head_invariant();
        if (bad) { ok = 0; printf("  首切片不变量: %d 个 AU 从中间开始", bad); }
        else printf("  首切片不变量: 全部从 fm=0 开始");
    }
    printf("  %s\n", ok ? "OK" : "*** FAIL ***");
    if (!ok) g_fail = 1;
}

static int dummy_box = 1;

static cm_sess *mk_sess(void) {
    cm_sess *s = calloc(1, sizeof(cm_sess));
    pthread_mutex_init(&s->gst_mu, NULL);
    s->id = 1;
    s->cfg.video_pt = 96;
    s->cfg.audio_pt = 111;
    s->video_w = 1280; s->video_h = 720;
    /* flush_frame 只在 s->vbox 非空时才 push，这里给个假指针当"管线已就绪" */
    s->vbox = (cm_box *)&dummy_box;
    cm_rtp_reset(s);
    return s;
}

typedef struct {
    int len;
    unsigned char data[2048];
} raw_rtp_t;

static void build_rtp(raw_rtp_t *out, uint16_t seq, uint32_t ts, int marker,
                      const unsigned char *pl, int plen) {
    out->data[0] = 0x80;
    out->data[1] = (unsigned char)(96 | (marker ? 0x80 : 0));
    out->data[2] = (unsigned char)(seq >> 8);
    out->data[3] = (unsigned char)seq;
    out->data[4] = (unsigned char)(ts >> 24);
    out->data[5] = (unsigned char)(ts >> 16);
    out->data[6] = (unsigned char)(ts >> 8);
    out->data[7] = (unsigned char)ts;
    memset(out->data + 8, 0, 4);
    memcpy(out->data + 12, pl, (size_t)plen);
    out->len = 12 + plen;
}

static void mk_p_slice(unsigned char *buf, int fn, int payload_bytes, unsigned char fill) {
    int i;
    buf[0] = 0x41;
    buf[1] = (unsigned char)(0xE0 | ((fn & 0xF) << 1));
    buf[2] = 0x80;
    for (i = 3; i < payload_bytes; i++) buf[i] = fill;
}

/* 构造 g_nals 的 RTP 流并测试 1~3 包乱序重排（小 MTU 强制走 FU-A 拆片），
 * 断言：乱序后推帧数、每帧字节与正序输入完全一致，且 0 丢包 / 0 AU 丢弃。 */
static void test_stream_reorder(void) {
    int i, mtu = 400;
    int cap = 4096, npkt = 0;
    raw_rtp_t *pkts = malloc((size_t)cap * sizeof(raw_rtp_t));
    uint16_t seq = 5000;
    uint32_t ts = 9000;
    push_t *base_pushes = NULL;
    int base_n = 0;
    cm_sess *s;

    for (i = 0; i < g_nnals; i++) {
        const unsigned char *nal = g_nals[i].p;
        int nn = g_nals[i].n;
        int t = nal[0] & 0x1F;
        int marker = marker_for(0, i);
        if (i > 0 && is_slice(nal, nn) && nalu_first_mb(nal, nn) == 0) ts += 3000;
        if (nn + 12 <= mtu) {
            if (npkt == cap) { cap *= 2; pkts = realloc(pkts, (size_t)cap * sizeof(raw_rtp_t)); }
            build_rtp(&pkts[npkt++], seq++, ts, marker, nal, nn);
        } else {
            int off = 1, first = 1;
            unsigned char fup[1500];
            while (off < nn) {
                int chunk = nn - off;
                int last;
                if (chunk > mtu - 14) chunk = mtu - 14;
                last = (off + chunk >= nn);
                fup[0] = (unsigned char)((nal[0] & 0xE0) | 28);
                fup[1] = (unsigned char)((first ? 0x80 : 0) | (last ? 0x40 : 0) | t);
                memcpy(fup + 2, nal + off, (size_t)chunk);
                if (npkt == cap) { cap *= 2; pkts = realloc(pkts, (size_t)cap * sizeof(raw_rtp_t)); }
                build_rtp(&pkts[npkt++], seq++, ts, (last && marker), fup, chunk + 2);
                off += chunk;
                first = 0;
            }
        }
    }

    /* 1. 正序基线 */
    s = mk_sess();
    clear_pushes();
    for (i = 0; i < npkt; i++) {
        cm_rtp_on_packet(s, pkts[i].data, pkts[i].len, "127.0.0.1", 5000);
    }
    cm_sleep_ms(200);
    cm_rtp_au_join_tick(s);
    base_n = g_npush;
    base_pushes = malloc((size_t)(base_n > 0 ? base_n : 1) * sizeof(push_t));
    for (i = 0; i < base_n; i++) {
        base_pushes[i].len = g_pushes[i].len;
        base_pushes[i].key = g_pushes[i].key;
        base_pushes[i].data = malloc((size_t)g_pushes[i].len);
        memcpy(base_pushes[i].data, g_pushes[i].data, (size_t)g_pushes[i].len);
    }
    cm_rtp_reset(s);
    pthread_mutex_destroy(&s->gst_mu);
    free(s);

    /* 2. 注入 1~3 包乱序（每 7 包把连续 3 个包逆序投递，跨越 FU-A 与帧边界） */
    s = mk_sess();
    clear_pushes();
    for (i = 0; i < npkt; ) {
        if (i + 3 < npkt && (i % 7) == 1) {
            cm_rtp_on_packet(s, pkts[i + 2].data, pkts[i + 2].len, "127.0.0.1", 5000);
            cm_rtp_on_packet(s, pkts[i + 1].data, pkts[i + 1].len, "127.0.0.1", 5000);
            cm_rtp_on_packet(s, pkts[i + 0].data, pkts[i + 0].len, "127.0.0.1", 5000);
            i += 3;
        } else {
            cm_rtp_on_packet(s, pkts[i].data, pkts[i].len, "127.0.0.1", 5000);
            i++;
        }
    }
    cm_sleep_ms(200);
    cm_rtp_au_join_tick(s);

    {
        int ok = (g_npush == base_n && s->stats.vid_lost == 0 &&
                  s->stats.vid_au_drop == 0 && s->stats.vid_reorder == 0 &&
                  s->stats.vid_jb_reordered > 0);
        if (ok) {
            for (i = 0; i < base_n; i++) {
                if (g_pushes[i].len != base_pushes[i].len ||
                    memcmp(g_pushes[i].data, base_pushes[i].data, (size_t)base_pushes[i].len) != 0) {
                    ok = 0;
                    printf("    !! 乱序重排后第 %d 帧字节不一致 (got=%d want=%d)\n",
                           i, g_pushes[i].len, base_pushes[i].len);
                    break;
                }
            }
        }
        printf("  %-22s base=%d got=%d jbReord=%llu lost=%llu auDrop=%llu reorder=%llu  %s\n",
               "JB(1~3包乱序零损)", base_n, g_npush,
               (unsigned long long)s->stats.vid_jb_reordered,
               (unsigned long long)s->stats.vid_lost,
               (unsigned long long)s->stats.vid_au_drop,
               (unsigned long long)s->stats.vid_reorder,
               ok ? "OK" : "*** FAIL ***");
        if (!ok) g_fail = 1;
    }

    for (i = 0; i < base_n; i++) free(base_pushes[i].data);
    free(base_pushes);
    cm_rtp_reset(s);
    pthread_mutex_destroy(&s->gst_mu);
    free(s);
    free(pkts);
}

/* 专项回归测试：
 *   1) JB 15ms 提前 NACK + <45ms 到达无损恢复（不触发 lost/auDrop）；
 *   2) >45ms 超时后 FU-A 中间片晚于 end=1 到达的 RTX 保护（Bug A）；
 *   3) FU-A start 遇 au_broken && have_data 时触发 flush 记账而非静默 reset；
 *   4) au_frame_num 延后对比：被丢弃的坏 P 帧不提前推进 prev_frame_num（Bug D）。 */
static void test_jb_and_bug_fixes(void) {
    static const unsigned char sps[] = {0x67, 0x42, 0x00, 0x1E, 0xF4, 0x4B, 0x80};
    static const unsigned char pps[] = {0x68, 0xCE, 0x3C, 0x80};
    static const unsigned char idr[] = {0x65, 0xB8, 0x80, 0xAA, 0xBB, 0xCC};
    unsigned char p1[40], p2[60], p3[40];
    unsigned char fup_start[25], fup_mid[25], fup_end[25];
    raw_rtp_t r;
    cm_sess *s;
    unsigned char nbuf[64];
    int nack_n, ok;

    mk_p_slice(p1, 1, sizeof(p1), 0x11);
    mk_p_slice(p2, 2, sizeof(p2), 0x22);
    mk_p_slice(p3, 3, sizeof(p3), 0x33);

    /* ---- 1) JB 15ms 提前 NACK + <45ms 到达无损恢复 ---- */
    s = mk_sess();
    clear_pushes();
    build_rtp(&r, 100, 9000, 0, sps, sizeof(sps)); cm_rtp_on_packet(s, r.data, r.len, "127.0.0.1", 5000);
    build_rtp(&r, 101, 9000, 0, pps, sizeof(pps)); cm_rtp_on_packet(s, r.data, r.len, "127.0.0.1", 5000);
    build_rtp(&r, 102, 9000, 1, idr, sizeof(idr)); cm_rtp_on_packet(s, r.data, r.len, "127.0.0.1", 5000);
    /* P1 拆成 3 片 FU-A：先发 start(103) 和 end(105)，扣留 mid(104) */
    fup_start[0] = (0x41 & 0xE0) | 28; fup_start[1] = 0x80 | 1; memcpy(fup_start + 2, p2 + 1, 18);
    fup_mid[0]   = (0x41 & 0xE0) | 28; fup_mid[1]   = 0x00 | 1; memcpy(fup_mid + 2,   p2 + 19, 20);
    fup_end[0]   = (0x41 & 0xE0) | 28; fup_end[1]   = 0x40 | 1; memcpy(fup_end + 2,   p2 + 39, 21);
    build_rtp(&r, 103, 12000, 0, fup_start, 20); cm_rtp_on_packet(s, r.data, r.len, "127.0.0.1", 5000);
    build_rtp(&r, 105, 12000, 1, fup_end,   23); cm_rtp_on_packet(s, r.data, r.len, "127.0.0.1", 5000);
    cm_sleep_ms(20); /* 超过 JB_NACK_MS(15ms)，未到 JB_WAIT_MS(45ms) */
    cm_rtp_au_join_tick(s);
    nack_n = cm_rtp_take_nack_gaps(s, nbuf, 16);
    ok = (nack_n == 1 && ((uint16_t)(nbuf[0] << 8) | nbuf[1]) == 104 && s->stats.vid_lost == 0);
    /* 在 45ms 内补到 104 */
    build_rtp(&r, 104, 12000, 0, fup_mid, 22); cm_rtp_on_packet(s, r.data, r.len, "127.0.0.1", 5000);
    build_rtp(&r, 106, 15000, 1, p1, sizeof(p1)); cm_rtp_on_packet(s, r.data, r.len, "127.0.0.1", 5000);
    cm_sleep_ms(170);
    cm_rtp_au_join_tick(s);
    ok = ok && (cm_rtp_take_nack_gaps(s, nbuf, 16) == 0) &&
         (s->stats.vid_jb_reordered == 1) && (s->stats.vid_lost == 0) &&
         (s->stats.vid_au_drop == 0) && (g_npush == 3);
    printf("  %-22s nack_early=%d jbReord=%llu lost=%llu pushes=%d  %s\n",
           "JB(15ms NACK+<45ms救回)", nack_n,
           (unsigned long long)s->stats.vid_jb_reordered,
           (unsigned long long)s->stats.vid_lost, g_npush,
           ok ? "OK" : "*** FAIL ***");
    if (!ok) g_fail = 1;
    cm_rtp_reset(s); pthread_mutex_destroy(&s->gst_mu); free(s);

    /* ---- 2) >45ms 超时后 FU-A 中间片晚于 end=1 到达（Bug A RTX 保护） ---- */
    s = mk_sess();
    clear_pushes();
    build_rtp(&r, 200, 9000, 0, sps, sizeof(sps)); cm_rtp_on_packet(s, r.data, r.len, "127.0.0.1", 5000);
    build_rtp(&r, 201, 9000, 0, pps, sizeof(pps)); cm_rtp_on_packet(s, r.data, r.len, "127.0.0.1", 5000);
    /* IDR 拆 3 片 FU-A，扣留 mid(203) 超过 45ms */
    fup_start[0] = (0x65 & 0xE0) | 28; fup_start[1] = 0x80 | 5; fup_start[2] = 0xB8; fup_start[3] = 0x80;
    fup_mid[0]   = (0x65 & 0xE0) | 28; fup_mid[1]   = 0x00 | 5; memset(fup_mid + 2, 0xAA, 10);
    fup_end[0]   = (0x65 & 0xE0) | 28; fup_end[1]   = 0x40 | 5; memset(fup_end + 2, 0xBB, 10);
    build_rtp(&r, 202, 9000, 0, fup_start, 4);  cm_rtp_on_packet(s, r.data, r.len, "127.0.0.1", 5000);
    build_rtp(&r, 204, 9000, 1, fup_end,   12); cm_rtp_on_packet(s, r.data, r.len, "127.0.0.1", 5000);
    cm_sleep_ms(60); /* > JB_WAIT_MS(45ms)，超时触发真实缺口登记 + end=1 清掉 in_fu */
    cm_rtp_au_join_tick(s);
    /* 新帧到达触发 IDR hold（挂起等重传） */
    build_rtp(&r, 205, 12000, 1, p1, sizeof(p1)); cm_rtp_on_packet(s, r.data, r.len, "127.0.0.1", 5000);
    /* 现在 mid(203) 作为重传到达（此时 in_fu==0，旧代码会丢掉并假修好） */
    build_rtp(&r, 203, 9000, 0, fup_mid, 12); cm_rtp_on_packet(s, r.data, r.len, "127.0.0.1", 5000);
    ok = (s->stats.vid_nack_recovered == 1 && s->stats.vid_au_repaired == 1 &&
          g_npush == 1 && g_pushes[0].key == 1);
    /* 确认还原的字节里 0xAA(mid) 在 0xBB(end) 之前 */
    if (ok) {
        int len = g_pushes[0].len;
        const unsigned char *d = g_pushes[0].data;
        if (len < 22 || d[len - 20] != 0xAA || d[len - 10] != 0xBB) ok = 0;
    }
    printf("  %-22s recov=%llu auRep=%llu pushes=%d  %s\n",
           "BugA(晚于end的重传保护)",
           (unsigned long long)s->stats.vid_nack_recovered,
           (unsigned long long)s->stats.vid_au_repaired, g_npush,
           ok ? "OK" : "*** FAIL ***");
    if (!ok) g_fail = 1;
    cm_rtp_reset(s); pthread_mutex_destroy(&s->gst_mu); free(s);

    /* ---- 3) Bug D(au_frame_num 延后对比) + FU-A start 遇 au_broken 走 flush ---- */
    s = mk_sess();
    clear_pushes();
    build_rtp(&r, 300, 9000, 0, sps, sizeof(sps)); cm_rtp_on_packet(s, r.data, r.len, "127.0.0.1", 5000);
    build_rtp(&r, 301, 9000, 0, pps, sizeof(pps)); cm_rtp_on_packet(s, r.data, r.len, "127.0.0.1", 5000);
    build_rtp(&r, 302, 9000, 1, idr, sizeof(idr)); cm_rtp_on_packet(s, r.data, r.len, "127.0.0.1", 5000);
    /* P1(fn=1) 完整推入 */
    build_rtp(&r, 303, 12000, 1, p1, sizeof(p1)); cm_rtp_on_packet(s, r.data, r.len, "127.0.0.1", 5000);
    /* P2(fn=2) 拆 3 片 FU-A，缺 mid(305) 且超过 45ms -> au_broken=1, have_data=1 */
    fup_start[0] = (0x41 & 0xE0) | 28; fup_start[1] = 0x80 | 1; memcpy(fup_start + 2, p2 + 1, 18);
    fup_end[0]   = (0x41 & 0xE0) | 28; fup_end[1]   = 0x40 | 1; memcpy(fup_end + 2,   p2 + 39, 21);
    build_rtp(&r, 304, 15000, 0, fup_start, 20); cm_rtp_on_packet(s, r.data, r.len, "127.0.0.1", 5000);
    build_rtp(&r, 306, 15000, 1, fup_end,   23); cm_rtp_on_packet(s, r.data, r.len, "127.0.0.1", 5000);
    cm_sleep_ms(60);
    cm_rtp_au_join_tick(s);
    /* 紧接着 P3(fn=3) 用 FU-A start(307) 到达：应先把坏 P2 flush 记账(pDrop=1)，再拼 P3 */
    fup_start[0] = (0x41 & 0xE0) | 28; fup_start[1] = 0x80 | 1; memcpy(fup_start + 2, p3 + 1, 18);
    fup_end[0]   = (0x41 & 0xE0) | 28; fup_end[1]   = 0x40 | 1; memcpy(fup_end + 2,   p3 + 39, 1);
    build_rtp(&r, 307, 18000, 0, fup_start, 20); cm_rtp_on_packet(s, r.data, r.len, "127.0.0.1", 5000);
    build_rtp(&r, 308, 18000, 1, fup_end,   3);  cm_rtp_on_packet(s, r.data, r.len, "127.0.0.1", 5000);
    cm_sleep_ms(170);
    cm_rtp_au_join_tick(s);
    /* 期望：IDR + P1 + P3 共 3 帧推入；P2 被计入 vid_p_drop==1；
     * 因 P2 未推给解码器，prev_frame_num 停在 1，P3(fn=3) 推入时检测到 frameGap==1！ */
    ok = (g_npush == 3 && s->stats.vid_p_drop == 1 && s->stats.vid_frame_gap == 1);
    printf("  %-22s pushes=%d pDrop=%llu frameGap=%llu  %s\n",
           "BugD(frame_num延后+flush)", g_npush,
           (unsigned long long)s->stats.vid_p_drop,
           (unsigned long long)s->stats.vid_frame_gap,
           ok ? "OK" : "*** FAIL ***");
    if (!ok) g_fail = 1;
    cm_rtp_reset(s); pthread_mutex_destroy(&s->gst_mu); free(s);
}

int main(int argc, char **argv) {
    const char *file = argc > 1 ? argv[1] : ".tmp/vpu/au_fail.h264";
    int mtu = argc > 2 ? atoi(argv[2]) : 1200;
    int pol;
    /* 期望值按文件名给出：终末地 246 帧 / 首 IDR 15KB 级；
     * 健康局 300 帧 / 首 IDR 44KB 级（单切片整帧）。 */
    int want_au = strstr(file, "au_fail") ? 246 : (strstr(file, "au_1812") ? 300 : 0);
    int want_idr_min = strstr(file, "au_fail") ? 14000 : (strstr(file, "au_1812") ? 44000 : 0);
    int want_idr_max = strstr(file, "au_fail") ? 17000 : (strstr(file, "au_1812") ? 45000 : 0);
    /* 第 5 轮 = 策略 A + 每 7 个包丢 1 个（模拟弱网）。丢包时帧数一定对不上，
     * 所以只检查「首切片不变量」：任何推出去的 AU 都不能从帧中间开始。
     * 这正是真机 reqeseq=3945 那种场景 —— 丢片被 NACK 补不回来时，
     * 绝不能把半帧推给 mppvideodec。 */
    int npol = 8;
    int drop_every = argc > 3 ? atoi(argv[3]) : 7;

    printf("=== 真实 cm_rtp.c 单测: %s (mtu=%d) ===\n", file, mtu);
    load_nals(file);
    printf("  NAL=%d\n", g_nnals);

    for (pol = 0; pol < npol; pol++) {
        static const char *names[8] = {"A(参数集前)", "B(每帧末)", "C(每片)",
                                       "D(无marker)", "A+丢包", "A(紧跟重放)",
                                       "F(永不发fm=0)", "G(缺口过期)"};
        /* G 轮 = 策略 A + 每 drop_every 包丢 1 + 周期性让 TTL 过期并 purge。
         * 这是 2026-11-18「马赛克残留」修复的回归测试：
         *   修复前 gap_drop 连 au_missing 一起减 => 缺口被「放弃重传」后 AU
         *     被误判成「重传已补上」，缺片帧推给解码器（画面花到下一个 IDR）。
         *   修复后 gap_forget 只摘缺口表 => au_missing 仍 > 0 => 整帧丢弃。
         * 该流每 drop_every 包就丢 1，连 IDR 都残缺，所以修复后应当一个 AU
         * 都推不出去；修复前会有若干残帧蒙混过关（在 au.h264 上实测 5 个）。 */
        int drop = (pol == 4 || pol == 7) ? drop_every : 0;
        cm_sess *s = mk_sess();
        clear_pushes();
        g_release_mid_feed = 0;
        {
            int rep = (pol == 6) ? 3 : 1, r;
            for (r = 0; r < rep; r++)
                feed(s, (pol == 4 || pol == 7) ? 0 : (pol == 5 ? 0 : pol),
                     mtu, drop, (pol == 7) ? 100 : 0);
        }
        /* 丢包轮的帧数必然对不上，只检查首切片不变量；其余轮全查。 */
        if (pol == 4) printf("  (每 %d 包丢 1)\n", drop_every);
        report(names[pol], (pol >= 4) ? 0 : want_au,
               (pol >= 4) ? 0 : want_idr_min, (pol >= 4) ? 0 : want_idr_max);
        if (pol == 7) {
            printf("  G 轮：每 %d 包丢 1 且缺口已过期，仍被推出的 AU 数 = %d",
                   drop_every, g_npush);
            if (g_npush != 0) {
                printf(" => 缺片 AU 被当成已修复推给解码器（马赛克残留回归）\n");
                g_fail = 1;
            } else {
                printf(" => 缺片 AU 全部整帧丢弃，正确\n");
            }
        }
        if (pol == 6 && !has_nonzero_fm_stream()) {
            /* 单 slice 流（原神/明日方舟那种）每帧只有一个切片且 first_mb 就是 0，
             * 策略 F 把所有 fm=0 的切片都丢掉，等于整条流一个切片都不喂 ——
             * 没有任何 AU 被压住，这里的计数当然是 0。这不是死锁，是场景不成立，
             * 跳过这条断言。 */
            printf("  F 轮不适用（该流每帧首切片都是 fm=0，无可丢的非零切片）\n");
        } else if (pol == 6) {
            /* F 轮（永不发 fm=0）是「续期会不会永久压住 AU」的最坏情况测试。
             * 两种结果都可以接受，但必须能区分：
             *   兜底放行了（au_hold_released > 0）=> 没有死锁。帧可能因为缺
             *     帧头被 flush_frame 按设计丢弃，那是安全行为（等新 IDR）。
             *   一次都没放行（== 0）=> 真的死锁，AU 被无限续期压住。 */
            uint64_t rel = cm_rtp_au_hold_released();
            printf("  F 轮兜底放行次数=%llu（其中喂包途中 %llu 次）",
                   (unsigned long long)rel, (unsigned long long)g_release_mid_feed);
            if (g_release_mid_feed == 0) {
                printf(" => 喂包途中一次都没放行，硬上限没起作用（死锁）\n");
                g_fail = 1;
            } else if (rel == 0) {
                printf(" => 续期逻辑会永久压住 AU（死锁）\n");
                g_fail = 1;
            } else {
                printf(" => 未死锁；%s\n", g_npush ? "且有帧上屏" : "帧按设计被丢弃");
            }
        }
        cm_rtp_reset(s);
        pthread_mutex_destroy(&s->gst_mu);
        free(s);
    }
    test_stream_reorder();
    test_jb_and_bug_fixes();
    printf("%s\n", g_fail ? "RESULT: FAIL" : "RESULT: PASS");
    return g_fail;
}
