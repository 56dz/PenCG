/*
 * cm_rtp.c —— RTP 拆包（H.264 分片重组 + Opus 直通）+ keyframe 跟踪
 *
 * H.264 over RTP（RFC 6184）三种情况：
 *   1) 单 NAL：payload 第 1 字节就是 NAL 头，整包直接送
 *   2) STAP-A（nal_type 24）：跳过 1 字节后循环 [2 字节长度][NAL]
 *   3) FU-A（nal_type 28）：1 字节 FU indicator + 1 字节 FU header
 *        fu_indicator & 0xE0  -> 原 NAL 头的 F|NRI 位
 *        fu_header & 0x1F     -> 原 NAL type
 *        fu_header & 0x80     -> start，& 0x40 -> end
 *      start 时补回 NAL 头 (fu_indicator & 0xE0) | (fu_header & 0x1F)，
 *      end 时整帧 flush 到 appsrc。
 *
 * 一个 NAL 前面要加 Annex-B 起始码 00 00 00 01，因为 appsrc 的 caps 是
 * stream-format=byte-stream。SPS/PPS 也直接送，h264parse 会把它们归入 codec_data。
 *
 * 另外从 SPS 里解出真实分辨率（1280x720 之类），用于 media 事件和统计。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cm_session.h"

/* 一帧最大 4MB（1080p key frame 足够） */
#define FRAME_CAP (4 * 1024 * 1024)

/* 丢包触发的 PLI 最小间隔，防打爆网关（cm_kf_tick 的稳态节奏是 2 秒，
 * 这里要的是「一丢包立刻补一发」，两者互补） */
#define KF_REQ_MIN_MS 300
/* 前 N 条丢包日志详细打，之后每 100 条打一条，避免刷屏把真事件埋掉 */
#define LOSS_LOG_MAX 20
/* 连续丢多少个 AU 就升级为「强制等新 IDR」（1 个不算，单次丢包很常见） */
#define DROP_STREAK_FORCE_KF 3
/* ---- RTCP RR（bug1）统计用常量 ----
 * RR_MAX_DROPOUT：RFC 3550 A.1 的 MAX_DROPOUT。16 位序号差小于这个值就认为
 *   是「同一个 65536 周期内的正常前进」，否则当迟到/乱序包，不推进最高序号。
 * VIDEO_CLOCK_HZ：H.264 的 RTP 时钟固定 90000，抖动计算要把到达时刻换算到
 *   这个单位上（RFC 3550 A.8 的 transit 定义）。 */
#define RR_MAX_DROPOUT 3000u
#define VIDEO_CLOCK_HZ 90000u
/* AUDIO_CLOCK_HZ：Opus 的 RTP 时钟是 48000（RFC 7587 §4.1），抖动要换算到
 * 这个单位上。**不能**照抄视频的 90000 —— 混用会让音频 jitter 报出 1.875 倍
 * 的假值，网关据此做的 playout 调整就是错的。 */
#define AUDIO_CLOCK_HZ 48000u
/* 注意：这里**故意不做**「等 IDR 超时就放行 P 帧」的兜底。
 *
 * 试过、否掉了：没有 IDR 就没有参考帧，放行的 P 帧解出来必然是满屏绿块/花屏
 * —— 正好是 bug 4 用户报的那个症状，等于用「画面在动」换「画面全废」。
 * 现在的取舍是：没有完整 IDR 时宁可保持上一帧/黑场（冻结），也不往解码器里
 * 塞无参考帧的 P 帧。代价是「网关彻底不理 PLI 时会一直冻结」，此时靠
 * cm_media.c 的 "still no IDR ... gateway may be ignoring PLI" 告警定位，
 * 属于网关侧问题，不是本端能修的（见文档「遗留风险」第 1 条）。 */
/* ↑ 上面那段是 2026-11-12 的判断，**已被 2026-11-13 高铁现场证据推翻一半**。
 *
 * 现场（原神 yssy，高铁 Wi-Fi，丢包 5-8%）：
 *   `still no IDR (rx=74418 kfReq=468 gateDrop=15511 auDrop=401)`
 * 网关并没有不理我们（kfReq=468 说明 PLI 一直在发），是**每个 IDR 都被丢包
 * 打碎**：720p 的 IDR 有 30~60 个 RTP 包，5-8% 丢包率下几乎必缺一片，
 * 缺一片就整帧报废 → 再要一个 IDR → 再被撕。死循环。
 *
 * 于是「宁可冻结」变成了「永久冻结」：用户报的是「画面停了」，一停就是几分钟。
 * 结论：**冻结不能无限期**。现在的策略是三层：
 *   1) RTCP Generic NACK（cm_cmd.c 的 cm_nack_tick）把缺的包点名要回来，
 *      IDR AU 额外给一段 hold 窗口，让重传赶在丢弃之前到 —— 解决大多数；
 *   2) 坏掉的 P 帧不再清 have_kf（见 flush_frame），把「1 个坏 AU → 39 帧全丢」
 *      变回「只丢 1 帧」—— 这条收益最大；
 *   3) 真的连续 IDR_STARVE_RELAX_MS 拿不到任何 IDR 时，**放行 P 帧**：
 *      接受花屏，换回画面在动。花屏会被下一个 IDR 自愈，冻结不会。
 * 第 3 条只在 1、2 都救不回时触发，所以 vid_relax 长期为 0 是好现象。 */

/* IDR 饥饿兜底的放行阈值。
 *
 * 取值理由（3000~5000 之间权衡）：
 *   - 太短（<1s）：弱网下正常的「IDR 正在路上」会被误判，反而把好画面换成花屏；
 *     一个 IDR 在 5-8% 丢包下往往要重试 2~4 轮 NACK + 1~2 次 PLI 才拼全，
 *     实测耗时 1~3 秒。
 *   - 太长（>8s）：用户已经认定「卡死了」并开始戳屏幕。
 *   4000ms 覆盖了「NACK 两轮 + PLI 一次」的最坏情况，又远小于用户忍耐极限。 */
#define IDR_STARVE_RELAX_MS 4000

/* P1-7 修正（REVIEW-report P1-7）：饥饿放行后的「重新收紧」期限。
 *
 * 放行是用花屏换「画面在动」，但若网关此后只发 P 帧且都不坏，
 * have_kf 会永远是 1、闸门永久打开 —— 那就是无限花屏，
 * 而不是「用花屏换动画」。所以给放行一个上限：到期仍没有完整 IDR
 * 就重新关闸（会再冻结，但不会无限花屏），并再发一次 PLI。
 *
 * 10000ms 的依据：要比 IDR_STARVE_RELAX_MS(4s) 明显长——否则就变成
 * 「冻 4s → 放 10s → 再冻 4s」的频繁抖动；同时它要能覆盖
 * 「网关收到 PLI → 重建 GOP → IDR 到达」的最坏情况（通常 < 2s）。
 * 真机上若看到 relax 与收紧反复交替，说明网关根本不给 IDR，
 * 那就不是客户端能修的了。 */
#define RELAX_RESET_MS 10000

/* ★ 2026-11-18 晚自习现场新增：画质优先政策最多报几次 code:-8 换会话。
 *
 * evening.log 的 #6~#30（21:29:44 → 21:35:03）是 24 个连续会话，每个只活
 * 3~9 秒，全部死在同一条路径：
 *   网关重连后不补发 IDR（15 个会话整局 key1push=0，其余也只有 1 个且被
 *   丢包打碎 drop broken IDR AU 8819 bytes missing=1）
 *   → 画质优先 4 秒拿不到 IDR 就报 -8 换会话
 *   → 新会话仍不给 IDR → 再报 -8 → 死循环。整晚 relaxing gate = 0。
 *
 * 「换会话必定拿到新 IDR」这个前提在终末地上不成立，所以必须给次数上限。
 * 取 2：第一次 -8 是正常协商（多数局换完会话立刻出画）；连续第二次仍然
 * 拿不到 IDR，就说明这个游戏/这条链路根本不给关键帧，再换 20 次也一样。
 * 达到上限后退化为放行 P 帧（画面有马赛克但能继续玩），比每 3 秒重连强得多。 */
#define POLICY_MAX_GIVEUPS 2

/* ---------- RTCP Generic NACK（RFC 4585 §6.2.1，PT=205 FMT=1） ---------- */

/* 待重传缺口表容量。256 条 ≈ 5-8% 丢包率下 2~3 秒的缺口量
 * （30fps × 40 包/帧 × 0.06 ≈ 72 包/秒），够覆盖好几轮重试。 */
#define NACK_GAP_MAX 256
/* 每个缺口最多发几轮重传请求。IDR 给 5 轮（丢一个 IDR 要赔 39 个 P 帧，
 * 值得多花几次请求），普通 P 帧 3 轮（丢一帧只赔 33ms，不值得纠缠）。
 * 轮数放在优先级里派生，不再单独存字段。 */
#define NACK_ROUNDS_P   3
#define NACK_ROUNDS_IDR 5
/* 缺口记录的存活时间：超过就认为网关不会重传（或重传也来不及了），
 * 从表里删掉，避免无限攒垃圾。300ms 约覆盖 9 帧，足够 NACK 往返两轮。 */
#define NACK_GAP_TTL_MS 300
/* 优先级：2 = 属于 IDR AU / 携带 SPS/PPS，1 = 普通 P 帧缺口。 */
#define NACK_PRIO_IDR 2
#define NACK_PRIO_P   1

/* IDR AU 在 marker 之后额外等待重传的窗口。
 *
 * 这是 NACK 真正能救回 IDR 的关键：一个 AU 的所有分片是连着到的，marker
 * 一到就可以 flush；被 NACK 点名的那几个包最快也要一个 RTT 才回来。
 * 只对 IDR 生效：P 帧压这么久是纯延迟，丢一帧才 33ms，不值。
 *
 * ★ 2026-11-16 现场定案：原来写 30ms，而实测 RTT 是 65~258ms（中位数
 * 176ms）——窗口比一个 RTT 还短，等于从来没等到过重传。更要命的是窗口
 * 还被「下一帧的第一个 slice 到了就强制放行」这条路径绕过（30fps 下
 * 下一帧只隔 33ms，60fps 只隔 16.7ms），真机上 hold 日志与 drop 日志
 * 永远相邻两行，hold 实际等于 0。后果是「IDR 缺 1 片 → 整帧丢弃 →
 * have_kf=0 → 该会话再无 IDR（实测会话内 IDR 间隔可长达 604 秒）→
 * 画面永久停住 → 上屏看门狗 4 秒后报 -7 换会话」，用户看到的就是
 * 「玩几十秒就卡一下然后重连」。
 *
 * 现在取 250ms（≈1.4 个中位 RTT），并配套两件事：
 *   1. 窗口内到达的**新图像**整帧丢弃（见 handle_h264 开头的闸门），
 *      绝不允许拼进挂起的 AU；
 *   2. 只有 NACK 补回来的重传包能进，到期由 cm_rtp_flush_held 统一放行。 */
#define IDR_HOLD_MS 250

/* ---------- 切片区：AU 边界的真正判据（终末地全黑根因修复） ----------
 *
 * ★ 问题（2026-11-14 真机 + 离线码流对照，已定案）★
 * 有的编码器会把一帧切成多个 slice（H.264 的 slice，不是 RTP 分片）。
 * 明日方舟终末地就是每帧 8 个 slice（first_mb = 0/480/880/1360/1840/2240/
 * 2720/3120，1280 宽 = 320 宏块一行，每 slice 480 宏块 = 3 行）。
 *
 * 更糟的是：网关打 RTP marker 的位置**不是「一帧结束」，而是「一个切片组
 * 结束」** —— 实测它每 2~3 个 slice 就插一组 SPS/PPS 并在那里打 marker。
 * 于是我们旧代码的 `if (marker) flush_frame(s)` 把**一个完整的 15358 字节
 * IDR 拆成了 4 个 AU**推给解码器：
 *    AU#1 = 5409B（只含 first_mb 0/480/880/1360 → 覆盖约 53% 的宏块）
 *    AU#2 = 3742B（first_mb 1840）  AU#3 = 2969B（first_mb 2240）
 *    AU#4 = 3238B（first_mb 2720/3120）
 * mppvideodec 拿到只覆盖一半宏块的 IDR → 解码越界 → RK3562 VPU 报
 * `irq_status 0x001123` 并被内核强制复位（`mpp_rkvdec2 resetting...`）。
 * 复位丢掉全部参考帧，而终末地一局只给 1 个 IDR、网关又从不响应 NACK
 * 重传 ⇒ 永远等不到新的完整 IDR ⇒ 用户看到「声音正常、画面全黑/冻住」。
 * 对照组：健康局（原神/明日方舟等）的 IDR 是单 slice 44KB 整帧，
 * marker 就是帧边界，所以从来没出过这个问题。
 *
 * ★ 修复 ★
 * 不再无条件相信 marker，改用 H.264 自己的图像边界：**一个 slice 的
 * first_mb_in_slice == 0 才是「新图像开始」**。
 *   - first_mb == 0 且当前 AU 已在攒 slice → 先把旧的放出去，再开始新的；
 *   - marker 到了但 first_mb != 0（后面很可能还有同一帧的 slice）→ 先压住
 *     不放，等下一个 first_mb==0 的 slice 或超时再放。
 *
 * 为什么要超时兜底：万一同一帧的后续 slice 在网络上被拉开了间隔（或者
 * 干脆丢了），一直压着就等于永久不显画面。窗口取得很短，所以即使超时
 * 触发，代价也只是「和修复前一样」，不会更差。
 *
 * 正常路径的实际延迟是「一帧」：第 N 帧的最后一个 slice 带着 marker 被压住，
 * 第 N+1 帧的第一个 slice 一到就放行。20~30fps 下就是 33~50ms，云游戏
 * 能接受；换来的是绝不再把残缺 IDR 送进解码器（那会让 VPU 复位、整局全黑）。
 * 超时窗口取 150ms（见 AU_HOLD_MAX_MS）：远大于一帧间隔，所以只有码流
 * 真的静默时才会走到，不会误切。 */

/* 当前 AU 的分片索引容量：一个 720p IDR 约 30~60 个包，1080p 大 IDR 可到
 * 数百。512 足够，超了就停止记录（退化成「不能填洞」，不影响正确性）。 */
#define AU_SEG_MAX 512
/* 当前 AU 最多同时缺多少片（用于判断「洞补完了没有」）。 */
#define AU_MISS_MAX 256

/* ---------- 视频 RTP 乱序重排缓冲（校园网 1~3 包乱序根治） ----------
 *
 * 真机校园网实测（2026-11-30，au_a.h264 + DictPen 日志）：
 *   前 22 秒内 12 次 "rtp gap"，nackSent=1、nackRecovered=12、gapForgot=0 ——
 *   几乎全部都是 1~3 包的无线乱序（<15ms 到达），根本不是真丢包。
 *   没有重排缓冲时，1 包乱序直接打穿三条路径：
 *     1) FU-A 中间片晚于 end=1 到达 → 被 if(!in_fu) 丢弃但 gap_satisfied 仍清零
 *        au_missing → 缺片 AU 被当成「AU repaired」推给硬解（t287.h264 实测
 *        CABAC 失败、1208 宏块损毁）；
 *     2) FU-A start 晚 1 包到达 → 被 range check 判 stale 拒收 → 整帧 70 包报废；
 *     3) 新帧开头的乱序反向污染上一帧完整 AU → 被 FU-A start 的 rtp_reset_au()
 *        静默删除（au_a.h264 凭空少 3 帧、auDrop=0/pDrop=0/frameGap=0）。
 *
 * 在拆包器前面加 64 槽按 seq 重排缓冲：
 *   - 按序包（d==0）零拷贝直通，0ms 额外延迟；
 *   - 乱序包（0<d<64）暂存最多 JB_WAIT_MS(45ms)，等缺失 seq 到齐后严格按序投递；
 *   - 超过 JB_NACK_MS(15ms) 仍未到则提前登记 NACK，超过 JB_WAIT_MS 才判真丢包。 */
#define JB_CAP      64
#define JB_PKT_MAX  1600
#define JB_WAIT_MS  45
#define JB_NACK_MS  15


typedef struct {
    cm_buf frame;   /* 正在拼的帧（含 Annex-B 起始码） */
    int in_fu;
    int have_data;
    uint32_t last_ts;

    /* ---------- 以下为「丢包 → 半帧 → 马赛克残留」防护 ----------
     *
     * 这一整块是 bug 3 的根治点。历史代码（本文件旧版本）只按 NAL 类型
     * 拼接、从不看 RTP seq：丢一个 FU-A 中间片后，后面的片照样 append 进
     * 同一个 AU，end 时把**缺片的访问单元**推给 appsrc。mppvideodec 的
     * ignore-error 出厂是 true（skill: pipeline-video.md:262-282），解坏了
     * 不报错、直接用旧参考帧补齐错误宏块上屏 —— 用户看到的就是「上一帧的
     * 马赛克残留、局部卡住不动」。而且只要不再来 IDR，这块残留会一直留在
     * 参考帧里，所以症状是「持续」而不是「闪一帧」。
     *
     * 现在：任何缺口/乱序/重复都把当前 AU 标记为损坏，flush 时整帧丢弃，
     * 并在丢包瞬间补一次 PLI。**残缺的 AU 永远不进解码器。** */
    int      have_seq;      /* 是否已有可用序号基准 */
    uint16_t last_seq;      /* 上一个接受过的 RTP 序号 */
    int      au_broken;     /* 当前 AU 已缺片/乱序，flush 时必须整帧丢弃 */
    int      au_has_idr;    /* 当前 AU 含 IDR（NAL type 5）——只有这个才算关键帧 */
    int      au_has_sps;    /* 当前 AU 自带 SPS，不用补缓存 */
    int      au_has_pps;    /* 当前 AU 自带 PPS */
    int      au_has_slice;  /* 当前 AU 含切片（type 1/5）。只含参数集的 AU 不算一帧 */
    int      drop_streak;   /* 连续被丢弃的 AU 个数 */

    /* 最近一次 SPS / PPS（含 Annex-B 起始码）。丢包把参数集打掉时，
     * 下一个 IDR 前必须补插，否则解码器拿残缺参数集直接出绿块。 */
    cm_buf sps;
    cm_buf pps;
    int    sps_ok;
    int    pps_ok;
    cm_buf au_out;          /* 补插 SPS/PPS 时的输出暂存 */
    cm_buf au_sorted;       /* NACK 补洞后按 seq 重排的输出暂存 */

    /* ---------- 按 seq 定位的分片表（NACK 补洞的前提） ----------
     *
     * 旧版本只会「按到达顺序 append」。要让重传包能填回原位，必须记住
     * 每个分片在 frame 缓冲里的偏移，flush 时按 seq 重排再送解码器。
     *
     * 为什么不是「按序插入」：重传包永远晚于它后面的分片到达，按序插入
     * 意味着每次都要 memmove 半个 AU（一个 720p IDR 有 100KB+），在收包
     * 线程里做这个不划算。改成「先 append、flush 时插入排序」：正常情况
     * （无重传）分段表天然有序，直接走 frame 原样发送的快路径，零开销。 */
    struct {
        uint16_t seq;
        uint32_t off;   /* 在 frame 缓冲里的偏移 */
        uint32_t len;   /* 该分片字节数 */
    } segs[AU_SEG_MAX];
    int      seg_n;
    /* seg_ordered：分片是不是「按到达顺序就已经是 seq 顺序」。正常无重传时
     * 恒为 1，flush 直接送 frame（零拷贝、零排序）；一旦补洞包插进来就置 0，
     * flush 时走插入排序重建。 */
    int      seg_ordered;
    /* seg_overflow：分片表溢出（seg_n 撑满 AU_SEG_MAX）。一旦置位，flush
     * **放弃按 seq 重排**、直接用 frame 原始内容 —— 重排只输出登记过的段，
     * 溢出时重排会静默截断半个 AU（详见 au_seg_add 的注释）。 */
    int      seg_overflow;
    uint16_t au_first_seq;  /* 当前 AU 的最小/最大 seq（判定重传包归属） */
    uint16_t au_last_seq;
    int      au_have_range;
    /* au_broken_fixable：这个 AU 的损坏是「能靠重传补回来」的（缺口 / 丢片），
     * 而不是结构性的（STAP-A 长度字段越界）。前者在 au_missing 归零后可以
     * 把 au_broken 清掉继续用，后者只能整帧丢。 */
    int      au_broken_fixable;
    /* au_hold_state：IDR hold 窗口状态。0=没挂起 1=挂起等重传 2=已到期放行。
     * 见 IDR_HOLD_MS 的注释。 */
    int      au_hold_state;
    /* au_start_ms：当前 AU 的起始时刻。用来把「AU 开始之后登记的缺口」
     * 升级成 IDR 优先级 —— 缺口登记时我们还不知道这个包属于哪种 AU，
     * 等看见 IDR/SPS/PPS 才能补上优先级。 */
    uint64_t au_start_ms;
    /* 当前 AU 还缺哪些 seq（缺片补回来后从这里删）。au_missing 是计数，
     * 归零就说明「AU 其实完整了」—— 此时 au_broken 应当被清掉，
     * 而不是让一个已经被 NACK 救回来的 IDR 白白丢掉。 */
    uint16_t au_miss[AU_MISS_MAX];
    int      au_missing;
    /* IDR 的 hold 窗口：marker 到了但还在等重传时的放行时刻。
     * 0 = 没有挂起的 AU。见 IDR_HOLD_MS 的注释。 */
    uint64_t au_hold_until_ms;
    /* pkt_is_rtx：当前这个 RTP 包是 NACK 补回来的重传包（RTP 层判完 seq
     * 归属后置位）。hold 期间只允许重传包入帧，见 handle_h264 开头。
     * au_hold_drop：hold 期间被丢掉的新图像包数（诊断用，配合 holdRel/join）。 */
    int      pkt_is_rtx;
    uint64_t au_hold_drop;

    /* ---------- 切片区：真正的 AU 边界（见文件开头「切片区」大注释） ----------
     *
     * au_slices：当前 AU 已经攒了几个 slice。
     * au_last_first_mb：最后一个 slice 的 first_mb_in_slice。
     * au_multislice：这个 AU 是多 slice 帧（>1 个 slice）。只用来打日志
     *   和统计，判据不依赖它。
     * au_marker_pending：收到了 marker，但最后那个 slice 的 first_mb != 0，
     *   说明这多半只是「一个切片组」而不是「一帧结束」，先压着不放。
     * au_marker_until：压到什么时候必须放（超时兜底）。
     * au_joined：因为「first_mb!=0 的 slice 接在 marker 之后」而把两段
     *   拼回一帧的次数 —— 这是修复是否真的在起作用的直接证据。 */
    int      au_slices;
    int      au_last_first_mb;
    /* 本 AU 见过的最小 first_mb；flush 时用它判“头部宏块是否缺失”。 */
    int      au_min_first_mb;
    int      au_multislice;
    int      au_marker_pending;
    /* au_joined_counted：本次「压住」是否已经计过一次 au_joined。一帧里可能
     * 有多个切片组（终末地是 4 个），只在第一次接回时计数，避免一个数字既
     * 表示「接回了几次」又偷偷把一帧算成 4 次。 */
    int      au_joined_counted;
    uint64_t au_marker_until;
    /* ★ 硬上限：AU 开始被压住的那一刻的时间戳，**不随续期改变**。
     *
     * 为什么需要它：au_marker_until 会被「又来了一个切片」不断往后推，本意是
     * 「别在帧中间超时放行」。但如果一条流永远不再出现 first_mb==0（网关把帧头
     * 一直切掉、或者我们从一帧中间加入后再没等到完整帧），续期就会无限进行，
     * au_marker_until 永远到不了期，AU 被永久压住 → 一帧都不推 → 画面永久静止。
     * 这比「放行一帧残帧」更糟：残帧最多让解码器复位一次，而永久压住是不可恢复的。
     *
     * hostut 的策略 F（永不发 fm=0）就是这个场景，修复前 pushes=0、RESULT: FAIL。
     * 有了 au_hold_start_ms，压住最多持续 AU_HOLD_HARD_MAX_MS，之后必定放行。 */
    uint64_t au_hold_start_ms;
    /* 「压住后真的被放行」的次数（=超时兜底生效次数）。用来区分
     * 「兜底没生效、AU 被永久压住」和「兜底生效了、但这一帧因为缺帧头
     * 被 flush_frame 按设计丢弃」。两者最终都可能是 0 帧上屏，但前者是
     * 死锁（不可恢复），后者是安全行为（等新 IDR 就好）。 */
    uint64_t au_hold_released;
    uint64_t au_joined;
    /* au_slice_unknown：本 AU 里有 slice 的 first_mb 解析失败（数据太短、
     * 编码器用了我们没有预期的结构）。一旦置位就整帧退回「只看 marker」
     * 的旧行为 —— 解析不出来时宁可行为跟以前一样，也不能把画面卡住。 */
    int      au_slice_unknown;

    /* ---------- 待重传缺口表（收包侧写、发送侧读）----------
     * 每个条目 = 一个我们没收到、希望网关重发的 seq。带优先级和重发轮数，
     * 因为「IDR 缺一片」和「P 帧缺一片」的代价差 39 倍（真机实测），
     * 重传预算必须区别对待。 */
    struct {
        uint16_t seq;
        unsigned char prio;   /* NACK_PRIO_IDR / NACK_PRIO_P */
        unsigned char round;  /* 已经请求了几轮 */
        uint64_t t_ms;        /* 首次登记时刻（算 TTL / 判断该不该再要） */
    } gaps[NACK_GAP_MAX];
    int      gap_n;
    /* ★ 2026-11-18 新增：被放弃重传（TTL 过期 / 轮数用完）的缺口总数。
     * 这个数 >0 且 `AU repaired by retransmissions` 不再增长，就说明修复
     * 生效了 —— 缺片帧现在会被整帧丢弃，而不是被当成「补好了」推给解码器。
     * 它是「马赛克残留」问题的直接判据。 */
    uint64_t vid_gap_forgot;
    /* ★ 2026-11-22 新增：slice 头解析失败的累计次数。
     *
     * `au_slice_unknown` 置位后整帧退回「只看 marker」的旧行为，而多 slice 帧
     * 的 marker 打在每组切片之后 —— 于是这个 AU 会带着 1/8 的宏块被当成完整
     * 帧推给解码器（au_broken=0、missing=0、所有计数都显示"完整"）。解码器只
     * 更新那一片区域，其余区域保持上一帧内容，用户看到的正是「上一帧相同区域
     * 的像素残留」，且大面积变化时最明显（小范围移动恰好落在第一片里就看不出来，
     * 与用户 m22898 的描述完全吻合）。
     * 这个数 >0 就说明存在这条隐形路径，必须修。 */
    uint64_t au_slice_unknown_cnt;

    /* ★ 2026-11-23：整帧丢失检测。见 note_frame_num()。
     *
     * 现场（.tmp/slice/b1313.h264，用户 21:06 那局抓的 300 帧）：
     *   硬解出 300 帧、ffmpeg 只解出 290 帧，逐帧 md5 对齐后「前 200 帧完全
     *   相同，硬解多出第 201~210 帧」—— 这 10 帧在码流里根本不存在。
     *   frame_num 序列证实：pic201 的 frame_num 从 13 跳到 1（delta=4），
     *   全片 9 处断档、合计缺 10 帧，与硬解多出的 10 帧完全对应。
     *
     * 这些帧是**整帧丢失**（所有 RTP 包都没到），不是切片缺失 —— 所以那个
     * AU 从未被组装过，flush_frame 没有对象可丢，我们的所有完整性计数
     * （drop broken P/IDR AU、broken=、missing=）在设计上就看不见它。
     * 但 MPP 拿到 frame_num 断档的 P 帧时不报错，而是继续用旧内容补没刷新
     * 的区域 => 用户看到的「上一帧相同区域的像素残留」。 */
    int log2_fn;                /* SPS 里的 log2_max_frame_num（frame_num 位宽） */
    int prev_frame_num;
    int have_frame_num;
    int au_frame_num;           /* 当前 AU 首 slice 的 frame_num（-1 = 未知），仅在真正 push 时对比 */
    uint64_t vid_frame_gap;     /* 已检测到的整帧丢失总数（统计用） */

    /* 视频 RTP 乱序重排缓冲（位于 H.264 拆包器之前） */
    struct {
        int      used;
        uint16_t seq;
        uint32_t ts;
        int      marker;
        int      len;
        uint64_t arr_ms;
        unsigned char data[JB_PKT_MAX];
    } jb[JB_CAP];
    int      jb_count;
    int      jb_have_next;
    uint16_t jb_next_seq;
    uint64_t jb_stall_since_ms;
    int      jb_nack_queued;
    uint64_t jb_reordered;

    int sess_id;            /* 归属会话；换会话时整体复位（防跨局残留） */
} rtp_ctx;

static rtp_ctx g_rtp; /* 单会话足够：cgmedia 一次只跑一路云游戏 */
static pthread_mutex_t g_rtp_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_rtp_init = 0;

/* ==================== SPS 解析（拿真实分辨率） ==================== */

typedef struct {
    const unsigned char *p;
    int bits;
    int pos;
    int err;
} bitr;

static int br_u(bitr *b, int n) {
    int v = 0, i;
    if (b->err) return 0;
    if (b->pos + n > b->bits) { b->err = 1; return 0; }
    for (i = 0; i < n; i++) {
        int byte = b->p[(b->pos + i) >> 3];
        int bit = (byte >> (7 - ((b->pos + i) & 7))) & 1;
        v = (v << 1) | bit;
    }
    b->pos += n;
    return v;
}

static unsigned int br_ue(bitr *b) {
    int zeros = 0;
    unsigned int v;
    while (!b->err && br_u(b, 1) == 0) {
        zeros++;
        if (zeros > 32) { b->err = 1; return 0; }
    }
    if (zeros == 0) return 0;
    v = (unsigned int)br_u(b, zeros);
    return (unsigned int)((1u << zeros) - 1u + v);
}

static int br_se(bitr *b) {
    unsigned int u = br_ue(b);
    return (u & 1) ? (int)((u + 1) / 2) : -(int)(u / 2);
}

/* 去掉 H.264 防竞争字节 00 00 03 -> 00 00 */
static int unescape_rbsp(const unsigned char *src, int n, unsigned char *dst, int cap) {
    int i, o = 0, zeros = 0;
    for (i = 0; i < n; i++) {
        if (zeros >= 2 && src[i] == 0x03) { zeros = 0; continue; }
        if (o >= cap) break;
        dst[o++] = src[i];
        if (src[i] == 0) zeros++; else zeros = 0;
    }
    return o;
}

/* 解析 SPS NAL（含 1 字节 NAL 头），返回 0 成功 */
/* out_profile / out_level 可传 NULL。
 * 为什么要导出 profile：换画质时分辨率恒为 1280x720（真机日志实测），
 * 所以「马赛克/纯绿只出现在非流畅档」只能从码流参数变化上找原因 ——
 * 最可疑的就是 profile 从 baseline(66) 变成 high(100)，而 mppvideodec
 * 仍按旧 SPS 初始化。 */
static int sps_parse_size(const unsigned char *nal, int n, int *out_w, int *out_h,
                          int *out_profile, int *out_level, int *out_log2_fn) {
    unsigned char rbsp[512];
    bitr b;
    int profile, level = 0, chroma = 1, frame_mbs_only, w, h;
    unsigned int w_mbs, h_units;

    if (n < 4 || (nal[0] & 0x1F) != 7) return -1;
    n = unescape_rbsp(nal + 1, n - 1, rbsp, (int)sizeof(rbsp));
    if (n < 3) return -1;

    b.p = rbsp; b.bits = n * 8; b.pos = 0; b.err = 0;
    profile = br_u(&b, 8);
    br_u(&b, 8);            /* constraint flags */
    level = br_u(&b, 8);    /* level_idc */
    br_ue(&b);              /* seq_parameter_set_id */

    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 ||
        profile == 44 || profile == 83 || profile == 86 || profile == 118 ||
        profile == 128 || profile == 138 || profile == 139 || profile == 134 || profile == 135) {
        int v = 0;
        chroma = (int)br_ue(&b);
        if (chroma == 3) v = br_u(&b, 1);   /* separate_colour_plane_flag */
        (void)v;
        br_ue(&b);          /* bit_depth_luma_minus8 */
        br_ue(&b);          /* bit_depth_chroma_minus8 */
        br_u(&b, 1);        /* qpprime_y_zero_transform_bypass_flag */
        if (br_u(&b, 1)) {  /* seq_scaling_matrix_present_flag */
            int i, lists = (chroma != 3) ? 8 : 12;
            for (i = 0; i < lists && !b.err; i++) {
                if (br_u(&b, 1)) { /* scaling_list_present */
                    int j, size = (i < 6) ? 16 : 64;
                    int last = 8, next = 8;
                    for (j = 0; j < size && !b.err; j++) {
                        if (next != 0) next = (last + br_se(&b) + 256) % 256;
                        last = (next == 0) ? last : next;
                    }
                }
            }
        }
    }
    /* ★ 2026-11-23：log2_max_frame_num_minus4 以前直接丢掉，现在要留着 ——
     * 解码 slice 头里的 frame_num 必须知道它的位宽（见 note_frame_num）。 */
    {
        unsigned int l2 = br_ue(&b) + 4;
        if (out_log2_fn) *out_log2_fn = (l2 >= 1 && l2 <= 16) ? (int)l2 : 0;
    }
    {
        unsigned int poc_type = br_ue(&b);
        if (poc_type == 0) {
            br_ue(&b);      /* log2_max_pic_order_cnt_lsb_minus4 */
        } else if (poc_type == 1) {
            int i;
            br_u(&b, 1);    /* delta_pic_order_always_zero_flag */
            br_se(&b);      /* offset_for_non_ref_pic */
            br_se(&b);      /* offset_for_top_to_bottom_field */
            {
                unsigned int num = br_ue(&b);
                if (num > 255) { return -1; }
                for (i = 0; i < (int)num; i++) br_se(&b);
            }
        }
    }
    br_ue(&b);              /* max_num_ref_frames */
    br_u(&b, 1);            /* gaps_in_frame_num_value_allowed_flag */
    w_mbs = br_ue(&b) + 1;
    h_units = br_ue(&b) + 1;
    frame_mbs_only = br_u(&b, 1);
    if (!frame_mbs_only) br_u(&b, 1);   /* mb_adaptive_frame_field_flag */
    br_u(&b, 1);                        /* direct_8x8_inference_flag */
    w = (int)w_mbs * 16;
    h = (int)h_units * 16 * (2 - frame_mbs_only);

    if (br_u(&b, 1)) {                  /* frame_cropping_flag */
        unsigned int l = br_ue(&b), r = br_ue(&b), t = br_ue(&b), bo = br_ue(&b);
        int cw = (chroma == 1 || chroma == 2) ? 2 : 1;
        int ch = (chroma == 1) ? 2 : 1;
        int sub = frame_mbs_only ? 1 : 2;
        if (!b.err) {
            w -= (int)(l + r) * cw;
            h -= (int)(t + bo) * ch * sub;
        }
    }
    if (b.err || w <= 0 || h <= 0 || w > 8192 || h > 8192) return -1;
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    if (out_profile) *out_profile = profile;
    if (out_level) *out_level = level;
    return 0;
}

/* 解析 slice NAL（type 1 / 5）的 first_mb_in_slice 与 slice_type。
 *
 * 返回 0 成功，-1 失败（数据太短/不是 slice）。失败时调用方必须退回
 * 「只看 marker」的旧行为，绝不能让解析失败把画面卡住。
 *
 * 只解前 3 个 ue(v) 字段（first_mb_in_slice / slice_type /
 * pic_parameter_set_id），后面的 slice 头字段依赖 PPS，不需要。
 * 32 字节足够容纳这三个字段（first_mb 最大 8191 时也就 2 字节）。 */
static int slice_parse(const unsigned char *nal, int n, int *out_first_mb,
                       int *out_slice_type, int log2_fn, int *out_frame_num) {
    unsigned char rbsp[64];
    bitr b;
    unsigned int first_mb, slice_type, pps_id;
    int tn;

    if (!nal || n < 2) return -1;
    tn = nal[0] & 0x1F;
    if (tn != 1 && tn != 5) return -1;
    /* 剥掉 1 字节 NAL 头再反转义 —— 忘了这一步 first_mb 会恒等于 1/2，
     * 这是离线分析时踩过的坑（.tmp/vpu/slice.py 第一版就是这个 bug）。 */
    n = unescape_rbsp(nal + 1, n - 1, rbsp, (int)sizeof(rbsp));
    if (n < 2) return -1;
    b.p = rbsp; b.bits = n * 8; b.pos = 0; b.err = 0;
    first_mb = br_ue(&b);
    slice_type = br_ue(&b);
    if (b.err) return -1;
    if (first_mb > 8191 || slice_type > 9) return -1;
    if (out_first_mb) *out_first_mb = (int)first_mb;
    if (out_slice_type) *out_slice_type = (int)slice_type;
    /* ★ 2026-11-23：继续往后解 frame_num —— 它是「整帧丢失」唯一可靠的判据。
     * 字段顺序（H.264 7.3.3）：first_mb_in_slice(ue) / slice_type(ue) /
     * pic_parameter_set_id(ue) / [separate_colour_plane_flag 时 colour_plane_id(u2)]
     * / frame_num(u(log2_max_frame_num))。本机 profile_idc=66（baseline），
     * separate_colour_plane_flag 不存在，所以 pps_id 之后直接是 frame_num。
     * log2_fn<=0 表示 SPS 还没解到，此时跳过（不置错，仍返回成功）。 */
    if (log2_fn > 0 && log2_fn <= 16 && out_frame_num) {
        pps_id = br_ue(&b);
        if (!b.err && pps_id < 256) {
            unsigned int fn = (unsigned int)br_u(&b, log2_fn);
            if (!b.err) *out_frame_num = (int)fn;
        }
    }
    return 0;
}

/* ==================== 帧拼装 ==================== */

/* 前向声明：切片区（下面这几个函数）要用到它们，但它们的定义在文件后半段。 */
static void rtp_reset_au(void);
static void flush_frame(cm_sess *s);
static void kf_request(cm_sess *s, const char *why);   /* note_frame_num 要用 */
static void jb_check_timeout(cm_sess *s, uint64_t now);
static void jb_reset(void);
static void rtp_deliver_video(cm_sess *s, const unsigned char *payload, int plen,
                              int marker, uint16_t seq, uint32_t ts);

#define AU_HOLD_MAX_MS 150
/* 压住一个多 slice AU 的硬上限。软上限（AU_HOLD_MAX_MS）靠「码流静默」触发，
 * 只要还有包在来就永远到不了；硬上限从「开始压住」那一刻算起，不再续期，
 * 保证任何情况下 AU 都不会被无限压住。取 400ms ≈ 12 帧@30fps —— 明显长于
 * 任何正常的帧间隔或多 slice 装配时间，只有在码流真的不再给帧头时才会走到。 */
#define AU_HOLD_HARD_MAX_MS 400

/* 整帧丢失检测（★ 2026-11-23 新增，本文件里最重要的一处）。
 *
 * 现场铁证（.tmp/slice/b1313.h264，用户 21:06 那局抓的 300 帧码流）：
 *   · 同一份字节，设备 MPP 硬解出 300 帧，ffmpeg 软解只出 290 帧；
 *   · 逐帧 md5 对齐后「前 200 帧逐字节相同，硬解多出第 201~210 帧」；
 *   · 自写解析器看 frame_num：pic201 从 13 跳到 1（delta=4）、pic203 再跳
 *     2 帧，全片 9 处断档、合计缺 10 帧 —— 与硬解多出的 10 帧完全对应；
 *   · 把那 10 帧转成图，64.6% 的 16x16 块仍是上一帧内容，然后逐帧补上。
 *
 * 结论：这 10 帧是**整帧丢失**（所有 RTP 包都没到），不是切片缺失。所以那个
 * AU 从未被组装过，flush_frame 根本没有对象可丢 —— 我们的 drop broken P/IDR
 * AU、AU push broken=、missing= 这些计数在设计上就看不见它。
 *
 * MPP 拿到「frame_num 断档的 P 帧」时不报错，而是继续用旧内容补没刷新的区域，
 * 于是用户看到「上一帧相同区域的像素残留」，并且大面积变化时最明显（小范围
 * 移动恰好落在已刷新的片里就看不出来）—— 与用户 m22898 的描述完全吻合。
 *
 * 这里能做的只有两件事，都做：
 *   1. 立刻请求 IDR（PLI）。原来只能等网关的下一个自然 IDR，实测间隔可达
 *      604 秒，那期间残留一直挂着。
 *   2. 画质优先档顺便清 have_kf —— 该档的语义就是「宁可冻也不要错块」。
 *      流畅优先档**不清**，否则会先冻 4 秒（IDR_STARVE_RELAX_MS）才放行，
 *      比残留一两个 GOP 更难受。这是两个档位在此处的唯一差异。
 *
 * 判据说明：H.264 的 frame_num 对每个参考帧 +1（B 帧除外；本机 profile_idc=66
 * baseline 无 B 帧），回绕按 2^log2_max_frame_num 取模。IDR 会把 frame_num
 * 重置为 0，那是合法重置，不算丢失，所以 key 帧直接跳过断档判定。 */
static void note_frame_num(cm_sess *s, int key, int fn) {
    int l2, mod, delta;
    if (!s || !g_rtp.have_frame_num || g_rtp.log2_fn <= 0) {
        g_rtp.prev_frame_num = fn;
        g_rtp.have_frame_num = 1;
        return;
    }
    if (key) {                 /* IDR 合法重置 frame_num，不是丢失 */
        g_rtp.prev_frame_num = fn;
        return;
    }
    l2 = g_rtp.log2_fn;
    if (l2 < 1 || l2 > 16) { g_rtp.prev_frame_num = fn; return; }
    mod = 1 << l2;
    delta = (fn - g_rtp.prev_frame_num + mod) % mod;
    g_rtp.prev_frame_num = fn;
    if (delta <= 1) return;    /* 0=重复帧 1=正常递增 */
    g_rtp.vid_frame_gap += (uint64_t)(delta - 1);
    s->stats.vid_frame_gap += (uint64_t)(delta - 1);
    CM_LOGW("#%d whole frame(s) lost: frame_num %d -> %d (delta=%d), "
            "MPP will keep stale content until an IDR (total %llu) -> request IDR",
            s->id, (fn - delta + mod) % mod, fn, delta, (unsigned long long)g_rtp.vid_frame_gap);
    if (s->cfg.policy) s->have_kf = 0;
    kf_request(s, "whole frame lost");
}

/* 把一个 slice 登记进当前 AU，并判断它是不是「新图像的第一个 slice」。
 *
 * 返回 1 = 这是一个新图像的开头，调用方必须先把正在攒的 AU 放出去
 *          （否则两帧会被拼成一个 AU）。
 * 返回 0 = 同一帧的后续 slice，继续攒。
 *
 * ★ 这是本次修复的核心判据。H.264 规定 first_mb_in_slice == 0 的 slice
 * 一定是图像的起始 slice，所以它比 RTP marker **可靠得多** —— 网关可以在
 * 一个切片组后面就打 marker，但不能把一个图像的 first_mb 编错。 */
static int note_slice(int parsed, int first_mb) {
    if (!parsed) {
        /* 解析失败：这个 AU 里出现了我们看不懂的 slice。整帧退回旧行为
         * （只看 marker），宁可和以前一样，也不能把画面卡住。 */
        g_rtp.au_slice_unknown = 1;
        g_rtp.au_slice_unknown_cnt++;
        if (g_rtp.au_slice_unknown_cnt <= LOSS_LOG_MAX ||
            (g_rtp.au_slice_unknown_cnt % 50u) == 0) {
            CM_LOGW("slice header parse failed (#%llu) -> AU falls back to marker "
                    "boundary, may push a partial picture",
                    (unsigned long long)g_rtp.au_slice_unknown_cnt);
        }
        return 0;
    }
    if (first_mb == 0 && g_rtp.au_slices > 0) {
        /* 新图像开始。注意 au_slices 在这次调用里还没自增，所以 >0
         * 就说明「当前 AU 里已经攒了上一帧的 slice」。 */
        return 1;
    }
    /* ★ 真正的「接回」判定：marker 之后又来了同一帧的后续 slice，说明刚才
     * 那一下压住是对的 —— 我们确实把被 marker 切碎的一帧接回来了。
     *
     * 为什么计数放在这里而不是收到 marker 的地方：单 slice 流（原神、明日
     * 方舟那些健康局）每一帧都是「一个 slice + 一个 marker」，marker 之后
     * 直接就是下一帧的 first_mb==0，永远走不到这一行。所以健康局的
     * au_joined 恒为 0，终末地的 au_joined 才会涨 —— 这个数字因此能在真机
     * 上区分「修复在干活」和「修复没生效」，否则它只会等于帧数。 */
    if (g_rtp.au_marker_pending && !g_rtp.au_joined_counted) {
        g_rtp.au_joined_counted = 1;
        g_rtp.au_joined++;
    }
    g_rtp.au_last_first_mb = first_mb;
    /* 记录本 AU 见过的最小 first_mb。完整图像必定从 0 开始覆盖宏块，
     * 所以“没见过 0”就是头部缺失。用最小值而不是“先到的那个”，是为了对
     * 乱序不敏感：先到的可能是 fm=1840，但 fm=0 一到就把最小值拉回 0。 */
    if (g_rtp.au_slices == 0 || first_mb < g_rtp.au_min_first_mb) {
        g_rtp.au_min_first_mb = first_mb;
    }
    g_rtp.au_slices++;
    if (g_rtp.au_slices > 1) g_rtp.au_multislice = 1;
    /* 又来了一个 slice，说明这一帧还没结束：把兜底时间往后推，避免在帧
     * 中间超时放行（那会把残缺 AU 送给解码器）。只有真正静默满
     * AU_HOLD_MAX_MS 才会走到超时分支。 */
    if (g_rtp.au_marker_pending) {
        g_rtp.au_marker_until = cm_now_ms() + AU_HOLD_MAX_MS;
    }
    return 0;
}

/* AU 边界放行：先把正在攒的 AU 交出去，再让新图像从干净状态开始。
 *
 * 为什么不直接调 flush_frame：它可能因为「IDR 还在等 NACK 重传」而挂起
 * （IDR hold），挂起时**刻意不复位 AU 状态**（要留着等补洞）。此时若把
 * 新图像的 slice 直接追加进去，就会把两帧拼成一个畸形 AU 送进解码器 ——
 * 比丢帧糟糕得多。所以照 FU-A 分支的做法，挂起就强制放行一次。 */
static void au_flush_boundary(cm_sess *s) {
    if (!g_rtp.have_data) { rtp_reset_au(); return; }
    /* hold 中：新图像的包已被 handle_h264 顶部的闸门挡在门外，所以这里
     * 根本走不到「把两帧拼成畸形 AU」的危险路径；直接返回，让挂起的 IDR
     * 继续等重传，到期由 cm_rtp_flush_held 统一放行。 */
    if (g_rtp.au_hold_state == 1) return;
    flush_frame(s);
}

/* 一个 slice 传输完了 —— 判断现在能不能把 AU 交出去。
 *
 * marker 未必等于「一帧结束」（见文件开头「切片区」大注释），FU-A 的 end 也一样：
 * 一个大切片被拆成多个 RTP 包，end 只说明**这个切片**拼完了，不说明整帧
 * 拼完了。旧代码在 FU-A end 上无条件 flush_frame，于是多 slice 帧每送完
 * 一个切片就吐出一个残缺 AU —— 比 marker 那条路径还早出错。
 *
 * 所以两处都收敛到这里，按「这个 AU 目前长什么样」决定：
 *   1. 解析失败        → 退回旧行为（只看 marker），保证不劣化；
 *   2. 单 slice + 有 marker → marker 就是帧边界，立即放行（原神等零延迟）；
 *   3. 其余情况        → 压住，等下一个 first_mb==0 的 slice 到来时由
 *                        au_flush_boundary 放出去，或超时兜底。
 *
 * 超时取 150ms 而不是几十毫秒：正常多 slice 帧靠「下一帧的第一个 slice」
 * 就能放行，超时只在「码流真的停了」时才用得上；而如果超时太短，一旦某个
 * slice 稍微晚到就会把**残缺的 IDR** 放给解码器 —— 那正是 VPU 复位的原因。
 * 宁可画面晚 150ms，也不能再送残缺关键帧。 */

static void au_on_slice_done(cm_sess *s, int marker) {
    uint64_t now = cm_now_ms();
    if (g_rtp.au_slice_unknown) {
        /* 有 slice 解析不出来：这个 AU 的边界无法判断，整帧退回旧行为
         * —— 旧行为就是「只在 marker 上 flush」。
         * 若当前是晚到重传片，延迟到 rtp_deliver_video 摘完缺口后再 flush。 */
        if (marker && !g_rtp.pkt_is_rtx) flush_frame(s);
        return;
    }
    if (!marker) {
        /* 没有 marker：只是某个切片（或某个分片）结束了，帧还没结束。
         * 什么都不做 —— 继续攒，等下一个 first_mb==0 或超时兜底。
         * 这里绝不能计入 au_joined，否则这个数字就不再表示「我们真的
         * 把被 marker 切碎的帧接回来过几次」。 */
        return;
    }
    /* ★ 这里曾经有个「单 slice 帧直接放行、零延迟」的快速路径，已删除。
     *
     * 它判断的是「当前 AU 只有 1 个 slice」，可多 slice 帧的**第一个**
     * slice 也满足这个条件（au_multislice 要等第二个 slice 到来才会置位）。
     * 于是只要网关在「每组切片之后」都打 marker（我们观察到的正是这种），
     * 第一个 slice 就会被立刻放行 —— 绕了一圈又回到「把 IDR 切碎推给
     * 解码器」，等于修复失效。
     *
     * 现在一律压住，等下一个 first_mb==0 的 slice 到来才放行；单 slice 流
     * 也是同样机制，代价只是多等一帧（20~30fps 下 33~50ms）。云游戏里
     * 一帧的延迟完全是可接受的，换来的是绝不再送残缺关键帧。 */
    if (!g_rtp.au_marker_pending) {
        g_rtp.au_marker_pending = 1;
        g_rtp.au_joined_counted = 0;
        g_rtp.au_marker_until = now + AU_HOLD_MAX_MS;
        g_rtp.au_hold_start_ms = now;
        /* ★ 这里**不**计 au_joined：压住只是「有机会接回」，能不能接回要看
         * 后面有没有同一帧的后续 slice（计数在 note_slice 里做）。在这里
         * 计数会让单 slice 流每帧都 +1，这个数字就退化成帧数了。 */
    } else {
        /* 同一个 AU 里又来一个组边界：续期即可，不要重复计数。 */
        g_rtp.au_marker_until = now + AU_HOLD_MAX_MS;
    }
}

/* 供 stat JSON 读「这一局接回了多少个切片组」（cm_media.c 的 emit_stat）。 */
uint64_t cm_rtp_au_hold_released(void) { return g_rtp.au_hold_released; }

uint64_t cm_rtp_slice_unknown(void) { return g_rtp.au_slice_unknown_cnt; }

uint64_t cm_rtp_au_joined(void) {
    return g_rtp.au_joined;
}

/* 多 slice AU 的兜底放行 + 乱序重排缓冲超时推进。cm_media.c 的主循环每轮调一次。 */
void cm_rtp_au_join_tick(cm_sess *s) {
    if (!s) return;
    pthread_mutex_lock(&g_rtp_mu);
    uint64_t now = cm_now_ms();
    jb_check_timeout(s, now);
    now = cm_now_ms();
    int soft = (g_rtp.au_marker_until && (int64_t)(now - g_rtp.au_marker_until) >= 0);
    int hard = (g_rtp.au_hold_start_ms &&
                (int64_t)(now - g_rtp.au_hold_start_ms) >= (int64_t)AU_HOLD_HARD_MAX_MS);
    if (g_rtp.au_marker_pending && (soft || hard)) {
        g_rtp.au_marker_pending = 0;
        g_rtp.au_marker_until = 0;
        g_rtp.au_hold_start_ms = 0;
        g_rtp.au_hold_released++;
        CM_LOGD("#%d multislice AU held %.0fms without a new picture, flushing "
                "(%d slices, last fm=%d)", s->id, (double)AU_HOLD_MAX_MS,
                g_rtp.au_slices, g_rtp.au_last_first_mb);
        flush_frame(s);
    }
    pthread_mutex_unlock(&g_rtp_mu);
}


static int annexb_put(cm_buf *b, const unsigned char *nal, int n) {
    static const unsigned char sc[4] = {0, 0, 0, 1};
    if (cm_buf_put(b, sc, 4) < 0) return -1;
    return cm_buf_put(b, nal, (size_t)n);
}

/* ---------------- 拆包状态复位 ---------------- */

/* 复位「当前访问单元」的拼装状态。注意不清 seq 基准，也不清参数集缓存。 */
static void rtp_reset_au(void) {
    cm_buf_reset(&g_rtp.frame);
    g_rtp.have_data = 0;
    g_rtp.in_fu = 0;
    g_rtp.au_broken = 0;
    g_rtp.au_has_idr = 0;
    g_rtp.au_has_sps = 0;
    g_rtp.au_has_pps = 0;
    g_rtp.au_has_slice = 0;
    /* 分片表 / 缺失表 / hold 窗口全部随 AU 一起清。
     * gap_n（待重传表）**不在这里清** —— 缺口属于「已经丢掉的那个 AU」，
     * 但重传包回来时我们仍然希望能把它补进去（哪怕只能推给解码器当参考帧
     * 碎片也无害）。让它按 NACK_GAP_TTL_MS 自然过期，比在 AU 边界一刀切更宽容。
     * 补洞成功后 gap_satisfied 会精确摘除。 */
    g_rtp.seg_n = 0;
    g_rtp.seg_ordered = 1;
    g_rtp.seg_overflow = 0;
    g_rtp.au_have_range = 0;
    /* ★ F1 修正（REVIEW-report F1）：au_broken_fixable / au_start_ms 必须跟着
     * AU 一起复位。旧代码清了 11 个字段却漏这两个，后果很隐蔽：
     *   上一帧因为丢包置了 au_broken_fixable=1 → AU 复位后它还在 →
     *   下一帧如果是**结构性损坏**（STAP-A 长度字段越界，只置 au_broken、
     *   不置 fixable）而 au_missing 恰好是 0，那么 flush_frame 的
     *   `if (au_broken && au_broken_fixable && au_missing == 0)` 三条全中，
     *   于是打印「AU repaired by retransmissions」并**把一个被截断的 AU
     *   推进解码器**，污染参考帧链 —— 正是 bug3/bug4 的形态。
     * au_start_ms 不清也一样：STAP-A 分支从不设它（见 handle_h264 里的补设），
     *   残留下来的旧时刻会让 gap_upgrade_since 把本来无关的缺口升成 IDR 优先级。 */
    g_rtp.au_broken_fixable = 0;
    g_rtp.au_start_ms = 0;
    g_rtp.au_missing = 0;
    g_rtp.au_hold_state = 0;
    g_rtp.au_hold_until_ms = 0;
    g_rtp.pkt_is_rtx = 0;
    /* 切片区状态随 AU 一起清（au_joined 是全局累计计数，刻意不清）。 */
    g_rtp.au_slices = 0;
    g_rtp.au_last_first_mb = 0;
    g_rtp.au_min_first_mb = 0;
    g_rtp.au_multislice = 0;
    g_rtp.au_marker_pending = 0;
    g_rtp.au_joined_counted = 0;
    g_rtp.au_marker_until = 0;
    g_rtp.au_hold_start_ms = 0;
    g_rtp.au_slice_unknown = 0;
    g_rtp.au_frame_num = -1;
}

/* 整会话复位。g_rtp 是进程级单例，而 cgmedia 一次只跑一路云游戏：
 * 换局/重连时必须清干净，否则上一局的 seq 基准、残缺 AU、旧 SPS 会留到
 * 新一局，症状是「新一局一开就花屏/绿屏」（bug 4 的可疑成因之一）。 */
static void rtp_reset_all(void) {
    rtp_reset_au();
    jb_reset();
    g_rtp.have_seq = 0;
    g_rtp.last_seq = 0;
    g_rtp.drop_streak = 0;
    g_rtp.sps_ok = 0;
    g_rtp.pps_ok = 0;
    g_rtp.gap_n = 0;
    g_rtp.au_hold_state = 0;
    g_rtp.au_hold_until_ms = 0;
    g_rtp.pkt_is_rtx = 0;
    /* 换局时把「切片拼接」统计也清零：它是给用户看「这一局到底修好了没有」
     * 的判据，跨局累加就没有意义了。 */
    g_rtp.au_joined = 0;
    g_rtp.au_hold_released = 0;
    /* ★ 2026-11-23：frame_num 断档追踪必须跨会话清零 —— 新会话的第一个 IDR
     * 会把 frame_num 重置为 0，若保留上一局的 prev_frame_num 会谎报整片丢失。 */
    g_rtp.prev_frame_num = 0;
    g_rtp.have_frame_num = 0;
    cm_buf_reset(&g_rtp.sps);
    cm_buf_reset(&g_rtp.pps);
    cm_buf_reset(&g_rtp.au_out);
    cm_buf_reset(&g_rtp.au_sorted);
}

/* ---------------- 待重传缺口表 ---------------- */

/* 登记一个「没收到、希望重传」的 seq。重复登记直接忽略（同一个 seq 在
 * 重传期间会被多轮 NACK 覆盖，但表里只留一条）。 */
static void gap_add(uint16_t seq, unsigned char prio) {
    int i;
    if (!g_rtp_init) return;
    for (i = 0; i < g_rtp.gap_n; i++) {
        if (g_rtp.gaps[i].seq == seq) {
            /* 已登记：若这次判定为更高优先级（比如 AU 后来才知道是 IDR），升级它 */
            if (prio > g_rtp.gaps[i].prio) g_rtp.gaps[i].prio = prio;
            return;
        }
    }
    if (g_rtp.gap_n >= NACK_GAP_MAX) {
        /* 表满：丢最老的一条。宁可漏掉一个旧缺口，也不能因为表满而
         * 拒绝登记新的 —— 新缺口更可能还来得及重传。 */
        memmove(&g_rtp.gaps[0], &g_rtp.gaps[1],
                sizeof(g_rtp.gaps[0]) * (size_t)(NACK_GAP_MAX - 1));
        g_rtp.gap_n = NACK_GAP_MAX - 1;
    }
    g_rtp.gaps[g_rtp.gap_n].seq = seq;
    g_rtp.gaps[g_rtp.gap_n].prio = prio;
    g_rtp.gaps[g_rtp.gap_n].round = 0;
    g_rtp.gaps[g_rtp.gap_n].t_ms = cm_now_ms();
    g_rtp.gap_n++;
}

/* ===== 缺口表的两种「摘除」，语义必须严格区分（2026-11-18 定案）=====
 *
 * ★ 这是「校园网一直马赛克残留但从不冻结」的根因。
 *
 * 旧实现只有一个 gap_drop()，它同时做两件事：从 gaps[] 摘掉、并从
 * au_miss[] 摘掉且 au_missing--。而它被三处语义完全不同的地方调用：
 *   1) gap_purge_expired()      —— TTL(300ms) 过期，包**根本没收到**
 *   2) cm_rtp_take_nack_gaps()  —— 重发轮数用完，包**根本没收到**
 *   3) gap_take()               —— 重传真的回来了（唯一正确的调用）
 *
 * 于是 1 和 2 也会把 au_missing 减到 0，flush_frame() 那条
 *   if (au_broken && au_broken_fixable && au_missing == 0) { au_broken = 0;
 *       CM_LOGI("AU repaired by retransmissions"); }
 * 就命中 —— **缺片的 AU 被当成「已被重传修好」推给了解码器**。
 * 解码器用旧参考帧补错误宏块、污染参考链，画面就一直花到下一个 IDR。
 *
 * 现场证据（.tmp/mosaic/afternoon.log，51438 行，7 个会话）：
 *   - 94 次 rtp gap、109 次 retransmit recovered、23 次 AU repaired；
 *   - 1540 条 AU push **全部 broken=0 missing=0**（0 例外）；
 *   - 其中 9 条 AU repaired 前面根本没有 retransmit recovered；
 *   - decoder stalled=0 / video sink stalled=0 / native -7=0（没冻结，只有花屏）。
 *
 * 现在拆成两个函数：
 *   gap_forget(seq)    —— 只是「不等了」：摘 gaps[]，**au_miss 原样保留**，
 *                          于是 au_missing 永不归零，AU 一定被判残帧丢弃。
 *   gap_satisfied(seq) —— 真的收到了：摘 gaps[] 和 au_miss[]（原行为）。
 * 宁可丢一整帧，也不能把缺片的帧喂给解码器 —— 丢一帧只损失 33ms，
 * 而坏参考帧会污染到下一个 IDR（实测可达 604 秒）。
 */

/* 从缺口表里摘掉一个 seq，但**不**认为它被补上了（TTL 过期 / 轮数用完）。 */
static void gap_forget(uint16_t seq) {
    int i;
    for (i = 0; i < g_rtp.gap_n; i++) {
        if (g_rtp.gaps[i].seq == seq) {
            unsigned char round = g_rtp.gaps[i].round;
            uint64_t age = cm_now_ms() - g_rtp.gaps[i].t_ms;
            memmove(&g_rtp.gaps[i], &g_rtp.gaps[i + 1],
                    sizeof(g_rtp.gaps[0]) * (size_t)(g_rtp.gap_n - i - 1));
            g_rtp.gap_n--;
            g_rtp.vid_gap_forgot++;
            /* 限速打前 LOSS_LOG_MAX 条：这是「哪些洞最终没补上」的直接证据。 */
            if (g_rtp.vid_gap_forgot <= LOSS_LOG_MAX ||
                (g_rtp.vid_gap_forgot % 50u) == 0) {
                CM_LOGW("gap forgotten without retransmit (seq=%u, round=%d, age=%llums, total=%llu) -> AU stays broken",
                        (unsigned)seq, (int)round, (unsigned long long)age,
                        (unsigned long long)g_rtp.vid_gap_forgot);
            }
            break;
        }
    }
}

/* 从缺口表里摘掉一个 seq，并认为它已经补上了（只有确认收到才调）。 */
static void gap_satisfied(uint16_t seq) {
    int i;
    for (i = 0; i < g_rtp.gap_n; i++) {
        if (g_rtp.gaps[i].seq == seq) {
            memmove(&g_rtp.gaps[i], &g_rtp.gaps[i + 1],
                    sizeof(g_rtp.gaps[0]) * (size_t)(g_rtp.gap_n - i - 1));
            g_rtp.gap_n--;
            break;
        }
    }
    for (i = 0; i < g_rtp.au_missing; i++) {
        if (g_rtp.au_miss[i] == seq) {
            memmove(&g_rtp.au_miss[i], &g_rtp.au_miss[i + 1],
                    sizeof(g_rtp.au_miss[0]) * (size_t)(g_rtp.au_missing - i - 1));
            g_rtp.au_missing--;
            break;
        }
    }
}

/* 清掉超过 TTL 的缺口：网关要么不支持重传，要么重传也来不及了。
 * 这些 seq 留在表里只会让 NACK 报文越来越长、越来越没用。 */
static void gap_purge_expired(void) {
    uint64_t now = cm_now_ms();
    int i = 0;
    while (i < g_rtp.gap_n) {
        if (now > g_rtp.gaps[i].t_ms && (now - g_rtp.gaps[i].t_ms) > NACK_GAP_TTL_MS) {
            uint16_t sq = g_rtp.gaps[i].seq;
            /* ★ L2 修正（REVIEW-report L2）：摘缺口 + 同步摘 au_miss 这件事
             * 本来就由摘除函数负责，旧代码却在这里内联重写了一份。
             * ★ 2026-11-18：过期只能「忘掉」（gap_forget），绝不能算「补上」
             * ——否则 au_missing 被减到 0，缺片 AU 会被当成 repaired 推给
             * 解码器，画面就一直花（见 gap_forget 头的完整分析）。 */
            gap_forget(sq);
            /* R5 修正（REVIEW-report R5）：只有**落在当前 AU 的 seq 范围里**的
             * 缺口过期，才说明这个 AU 确定残缺。旧代码摘掉任意过期缺口就置
             * au_broken=1，而 NACK_GAP_TTL_MS(300ms) 远大于帧间隔(33ms)：
             * 上一帧遗留的缺口一过期，就把当前这个**完整**的 AU 打成残帧整帧丢掉。
             * 判据用 au_first_seq/au_last_seq —— 它们本来就为「判定重传包归属」
             * 而存在，之前却全文件无读取者。 */
            if (g_rtp.au_have_range) {
                int16_t d0 = (int16_t)(sq - g_rtp.au_first_seq);
                int16_t d1 = (int16_t)(sq - g_rtp.au_last_seq);
                if (d0 >= 0 && d1 <= 0) g_rtp.au_broken = 1; /* 洞被放弃了，这个 AU 确定是残的 */
            }
            /* au_have_range == 0 表示此刻没有正在拼的 AU（帧间空隙）。
             * 这时**绝不能**置 au_broken：这个标记只在 flush_frame 里被消费，
             * 而 STAP-A 与单 NAL 两条分支都不会在开头清它，于是它会被带到
             * 下一个 AU 上，把一帧好画面无端判成残帧丢掉。没有 AU 就没有
             * 可损坏的对象，直接什么都不做。 */
            continue;
        }
        i++;
    }
}

/* 把一个缺口登记进当前 AU 的缺失表（用于判断「洞补完了没有」）。 */
static void au_mark_missing(uint16_t seq) {
    int i;
    if (g_rtp.au_missing >= AU_MISS_MAX) return;
    for (i = 0; i < g_rtp.au_missing; i++) {
        if (g_rtp.au_miss[i] == seq) return;
    }
    g_rtp.au_miss[g_rtp.au_missing++] = seq;
}

/* 从当前 AU 的缺失表里摘掉一个 seq（迟到的重传包也算补上了）。
 * 返回 1 表示本来就在缺失表里 —— 调用方可以把这个包当成有效的重传收下。 */
static int au_miss_take(uint16_t seq) {
    int i;
    for (i = 0; i < g_rtp.au_missing; i++) {
        if (g_rtp.au_miss[i] == seq) {
            memmove(&g_rtp.au_miss[i], &g_rtp.au_miss[i + 1],
                    sizeof(g_rtp.au_miss[0]) * (size_t)(g_rtp.au_missing - i - 1));
            g_rtp.au_missing--;
            return 1;
        }
    }
    return 0;
}

/* 把当前 AU 的缺失 seq 列表格式化成 "a,b,c"（最多 max 个，末尾加 ...）。
 * 只给「丢帧」那几行日志用，方便把日志和 dump 出来的码流对起来。 */
static const char *au_miss_list(char *buf, size_t cap, int max) {
    int i, n = 0;
    buf[0] = 0;
    for (i = 0; i < g_rtp.au_missing && i < max; i++) {
        n += snprintf(buf + n, cap - (size_t)n, "%s%u", i ? "," : "",
                      (unsigned)g_rtp.au_miss[i]);
        if ((size_t)n + 8 >= cap) break;
    }
    if (g_rtp.au_missing > max && (size_t)n + 4 < cap) {
        snprintf(buf + n, cap - (size_t)n, ",...");
    }
    return buf;
}

/* 取走缺口表给 NACK 发送侧。
 *
 * 排序：IDR 优先级（prio=2）排前面 —— 真机 401 个 auDrop 换掉 15511 个
 * P 帧，说明「IDR 被撕」才是灾难源头，重传预算必须先给它。发送侧按这个
 * 顺序打包，一旦本条 NACK 报文装满了，被挤掉的只会是低优先级的 P 帧缺口。 */
int cm_rtp_take_nack_gaps(cm_sess *s, unsigned char *out, int cap_entries) {
    int n = 0, i, pass;
    if (!s || !out || cap_entries <= 0) return 0;
    pthread_mutex_lock(&g_rtp_mu);
    gap_purge_expired();

    /* 两趟：pass=0 只出 IDR 缺口（prio=2），pass=1 出 P 帧缺口。
     * 每出一条就把它自己的重发轮数 +1；超过该优先级的轮数上限就直接从表里
     * 摘掉 —— 再要网关也不会给了，留着只会挤占别人的重传预算。
     * 这样即使 cap_entries 很小（报文长度受限），被挤掉的也总是低优先级的
     * P 帧缺口，IDR 永远排在前面。 */
    for (pass = 0; pass < 2; pass++) {
        for (i = 0; i < g_rtp.gap_n && n < cap_entries; i++) {
            int is_idr = (g_rtp.gaps[i].prio == NACK_PRIO_IDR);
            int maxround = is_idr ? NACK_ROUNDS_IDR : NACK_ROUNDS_P;
            if (pass == 0 && !is_idr) continue;
            if (pass == 1 && is_idr) continue;
            if (g_rtp.gaps[i].round >= (unsigned char)maxround) {
                /* 轮数用完：摘掉，并从 AU 缺失表里同步删除。
                 * ★ 2026-11-18：轮数用完也只是「不等了」，不是「收到了」。
                 * 必须用 gap_forget 保留 au_miss，让这一帧被判残帧丢掉。
                 * gap_n-1 使下标 i 自然指向下一个元素，所以 i-- 保持不变。 */
                gap_forget(g_rtp.gaps[i].seq);
                i--;
                continue;
            }
            out[n * 4 + 0] = (unsigned char)(g_rtp.gaps[i].seq >> 8);
            out[n * 4 + 1] = (unsigned char)(g_rtp.gaps[i].seq & 0xFF);
            out[n * 4 + 2] = g_rtp.gaps[i].prio;
            out[n * 4 + 3] = g_rtp.gaps[i].round;
            g_rtp.gaps[i].round++;
            n++;
        }
        if (n >= cap_entries) break;
    }
    pthread_mutex_unlock(&g_rtp_mu);
    return n;
}

/* 缓存最近的 SPS/PPS（带 Annex-B 起始码的完整副本）。
 *
 * 为什么必须在 RTP 层缓存：网关并不保证每个 IDR 都自带 SPS/PPS ——
 * 常见形态是「开局一个 STAP-A 带 SPS+PPS，之后所有 IDR 都是裸 NAL」。
 * 一旦中途丢包把那个 STAP-A 丢了，或者在它到达之前就收到了 IDR，
 * 解码器就没有参数集可用。此时补插缓存是唯一能出画的办法。 */
static void cache_param_set(const unsigned char *nal, int n) {
    int t;
    if (n < 1) return;
    t = nal[0] & 0x1F;
    if (t == 7) {
        cm_buf_reset(&g_rtp.sps);
        g_rtp.sps_ok = (annexb_put(&g_rtp.sps, nal, n) == 0);
    } else if (t == 8) {
        cm_buf_reset(&g_rtp.pps);
        g_rtp.pps_ok = (annexb_put(&g_rtp.pps, nal, n) == 0);
    }
    /* ★ 这里**只缓存，不置 au_has_sps/au_has_pps**。
     * 那两个标志的语义是「当前 AU 的字节流里已经带了参数集」，而
     * flush_frame 正是靠它决定要不要补插缓存。早先在这里无条件置位，
     * 造成两个后果：
     *   1. 网关在帧中间插入的重复参数集（终末地每 2~3 个 slice 就插一组）
     *      会把标志置上，帧首那组真参数集一旦因为丢包没到，补插也永不
     *      触发 —— IDR 就这么裸着推给解码器了；
     *   2. 我们后来为了不让解码器在解一帧中途重配而丢弃中途参数集，
     *      丢弃后标志仍然是 1，于是这一帧一个参数集都不带。
     * 现在由真正把参数集写进 frame 的那几处负责置位。 */
}

/* 丢包/乱序后立刻补一次 PLI。
 *
 * 为什么不依赖 cm_kf_tick（cm_cmd.c:55-71）：
 *   它的稳态节奏是「每 2 秒最多 1 次」，判据只有 `have_kf && now - last_kf_ms < 2000`，
 *   **完全不感知丢包**。所以丢包之后最多要等 2 秒才可能补 PLI，这期间解码器
 *   一直拿越来越旧的参考帧解，用户看到的就是「马赛克残留持续存在」。
 * 这里在丢包瞬间补一发，形成「急发 + cm_kf_tick 慢补」两层保险。
 * 限速 KF_REQ_MIN_MS：一段音频大小的丢包风暴不能把 PLI 打成 DoS。 */
static void kf_request(cm_sess *s, const char *why) {
    uint64_t now = cm_now_ms();
    if (!s) return;
    if (s->stats.vid_kf_req_ms && now > s->stats.vid_kf_req_ms &&
        (now - s->stats.vid_kf_req_ms) < KF_REQ_MIN_MS) {
        return; /* 限速中，cm_kf_tick 会在后面兜 */
    }
    s->stats.vid_kf_req_ms = now;
    s->stats.vid_kf_req++;
    CM_LOGW("#%d video gap (%s) -> request IDR (PLI #%llu)", s->id, why,
            (unsigned long long)s->stats.vid_kf_req);
    cm_send_pli(s);
}

/* SPS 变化通知。
 *
 * 真机事实（2026-11-07 日志，逐次换档都对过）：换画质时 SPS 报的**分辨率恒为
 * 1280x720**，所以「档位越高分辨率越高」这个假设是错的 —— 马赛克/纯绿不是
 * 尺寸问题。剩下的唯二可能就是 (a) profile/level 变了而解码器仍按旧 SPS 初始化、
 * (b) 换档瞬间码流出现断点而 mppvideodec 没等到新 IDR。
 *
 * 所以这里做两件事：
 *   1. 把 profile/level 打进日志（以前只打宽高，profile 被丢弃，导致根本看不到变化）；
 *   2. profile/level/分辨率任一发生变化时，把 have_kf 清零并重发 PLI 突发，
 *      逼网关立刻给一个带新 SPS 的 IDR —— 这是「切档后画面花掉」最可能的解药。
 */
static void note_sps(cm_sess *s, int w, int h, int prof, int lev, int log2_fn) {
    int changed;
    int old_prof, old_lev;
    if (!s) return;
    old_prof = s->sps_profile;
    old_lev = s->sps_level;
    changed = (s->sps_profile && (old_prof != prof || old_lev != lev));
    s->sps_profile = prof;
    s->sps_level = lev;
    /* ★ 2026-11-23：frame_num 位宽随 SPS 一起更新（见 note_frame_num）。 */
    if (log2_fn > 0) g_rtp.log2_fn = log2_fn;
    s->video_w = w;
    s->video_h = h;
    pthread_mutex_lock(&s->gst_mu);
    if (s->vbox) cm_box_set_caps_video(s->vbox, w, h);
    pthread_mutex_unlock(&s->gst_mu);
    CM_LOGI("#%d SPS reports %dx%d profile=%d level=%d%s", s->id, w, h, prof, lev,
            changed ? " (CHANGED)" : "");
    if (changed) {
        /* 换档：解码器必须从新的 SPS+PPS+IDR 重新起。清掉 have_kf 让 cm_kf_tick
         * 重走「连发 3 次 PLI」的突发节奏，否则它会以为关键帧还新鲜、不再要。 */
        s->have_kf = 0;
        s->kf_count = 0;
        s->pli_burst = 0;
        s->next_pli_ms = 0;
        /* P1-7：换档后「饥饿计时 / 放行期限」都要归零重计，
         * 否则旧的 relax_until_ms 会让新档的头几帧被当成「已放行」。 */
        s->kf_starve_ms = 0;
        s->relax_until_ms = 0;
        /* ★ 旧版本这里把「旧 profile」硬编码成 0 打出来（`..., s->id, 0, prof`），
         * 于是日志永远是 "changed (0 -> 100)"，看日志根本判断不出是不是真的换了档。
         * 现在如实打印 old_prof/old_lev。 */
        CM_LOGW("#%d SPS profile changed (%d -> %d, level %d -> %d), request fresh IDR",
                s->id, old_prof, prof, old_lev, lev);
    }
}

static void mark_keyframe(cm_sess *s) {
    s->kf_count++;
    s->have_kf = 1;
    s->last_kf_ms = cm_now_ms();
    /* P1-7：真 IDR 到了，饥饿放行的收紧计时作废 —— 闸门现在有真参考帧支撑。 */
    s->relax_until_ms = 0;
    s->kf_starve_ms = 0;
    /* 画质优先策略的「已通知 JS 换会话」标记也随之复位：真 IDR 到手说明这一轮
     * 饥饿结束了（可能是换会话回来了，也可能网关终于给了），下一段饥饿要能
     * 重新报一次 code:-8。 */
    s->policy_gave_up = 0;
    /* ★ 2026-11-18：真 IDR 到手 = 这一轮饥饿彻底结束，把 -8 的次数额度
     * 也还回去。否则一次「开局 24 连换」会把额度永久耗光，之后哪怕只是
     * 偶发饥饿也再不会走「换会话」这条首选路径了。 */
    s->policy_giveups = 0;
}

/* media 事件：首个视频帧上屏后立刻发（带分辨率 + fps），之后不再重复。
 *
 * ★ 这里原来要求「音频也 ready」才发（if (want_audio && !s->audio_ok) return;），
 *   真机踩过：第五人格那一局网关只发视频不发音频包（日志里没有
 *   "first audio packet pushed"），于是 media 事件永远发不出去，
 *   JS 侧 vizOn 一直是 false —— 而 play.vue 的 onTS 第一行就是
 *   `if (!this.vizOn) return;`，结果玩家点击**全部被静默丢弃**，
 *   表现为「画面在播但怎么点都没反应」。
 *
 *   画面能不能看只取决于视频；音频是附带的。所以现在只等 video_ok，
 *   audio 只作为事件里的布尔标志上报，不再阻塞。
 *   若之后音频才就绪、而首次上报的是 false，允许再补发一次（见 audio 分支）。 */
static void emit_media_if_needed(cm_sess *s) {
    if (!s->video_ok) return;
    /* media_ev_sent: 0=没发过 1=发过但那时没音频 2=已带音频发过
       音频晚到时补发一次，让 JS 侧把「静音」标志纠正过来。 */
    if (s->media_ev_sent == 2) return;
    if (s->media_ev_sent == 1 && !s->audio_ok) return;
    s->media_ev_sent = s->audio_ok ? 2 : 1;
    cm_emit(s,
            "{\"t\":\"media\",\"video\":true,\"audio\":%s,\"videoW\":%d,\"videoH\":%d,\"fps\":%d}",
            s->audio_ok ? "true" : "false",
            s->video_w > 0 ? s->video_w : 1280,
            s->video_h > 0 ? s->video_h : 720,
            s->fps > 0 ? s->fps : 60);
}

/* ---------------- AU 流 dump（诊断用，只在开关文件存在时生效） ----------------
 *
 * 为什么需要这个：终末地「平面已绑定 + 我们每秒稳定推 29 个 AU + 解码器至少
 * 输出过一帧」但用户肉眼全黑。这时「我们喂的码流本身是不是坏的」和
 * 「mppvideodec/kmssink 这一层是不是坏的」必须切开，否则只能猜。
 * 把实际推给 appsrc 的字节原样落盘，再用设备自带 ffmpeg 解一帧，就能一刀切开：
 *   - ffmpeg 能解出正常画面 ⇒ 码流是好的，问题在 mppvideodec 这一层；
 *   - ffmpeg 也解不出/解出黑帧 ⇒ 问题在我们的 AU 组装 / SPS-PPS 注入。
 *
 * ★ 三条硬约束（lead 明确要求）：
 *   1) 必须**从完整 IDR 开始**记录。从一个 P 帧开始的码流没有参考帧，
 *      ffmpeg 也解不出来，判断会直接错。所以只有当 key==1 才开始。
 *   2) 必须与实际 cm_box_push 的 out_p/out_n **完全一致**（含注入的 SPS/PPS），
 *      所以调用点紧贴 push 成功之后，传同一个指针。
 *   3) 必须限帧数。设备 /userdata 只剩 55MB，300 帧 ≈ 3~5MB 是安全上限。
 *
 * 开关：`adb shell touch /userdisk/miniapp/data/dumpau.txt`
 * 产物：/userdisk/miniapp/data/au.h264
 * 验证：ffmpeg -f h264 -i /userdisk/miniapp/data/au.h264 -frames:v 1 /tmp/f.png
 *
 * 关掉：删开关文件 + 重启 app。dump 完 300 帧后自动停止并打一行 CM_LOGI。 */
#define AU_DUMP_SWITCH   "/userdisk/miniapp/data/dumpau.txt"
#define AU_DUMP_FILE     "/userdisk/miniapp/data/au.h264"
/* ★ 2026-11-22 滚动抓流：交替写两个文件，永远保留「最近 300 帧」。
 *
 * 起因：抓到的 300 帧全是游戏加载界面（灰度差分 f001~f039 变化 0~1%），
 * 而用户报的像素残留发生在「游玩画面里打开地图/活动」这种大面积变化时刻。
 * 一次性从首个 IDR 开始写的模式只能抓到开局，永远赶不上问题现场。
 *
 * 滚动模式：写满 300 帧（≈10 秒）就关掉，下一个 IDR 重新开另一个文件。
 * 于是任何时刻磁盘上都有一份「刚刚的 10 秒」，用户一喊残留就能立刻取证。
 * 两份交替是为了避免「正在写的文件被读走」读到半截。 */
#define AU_DUMP_FILE_A   "/userdisk/miniapp/data/au_a.h264"
#define AU_DUMP_FILE_B   "/userdisk/miniapp/data/au_b.h264"
#define AU_DUMP_MAX_FRAMES 300
#define AU_DUMP_MAX_BYTES  (8u * 1024u * 1024u)

static int      g_dump_state = 0;   /* 0=未判定 1=关闭 2=记录中 3=已关闭 */
static FILE    *g_dump_fp = NULL;
static uint64_t g_dump_frames = 0;
static uint64_t g_dump_bytes = 0;
static int      g_dump_seg = 0;     /* 滚动抓流：写到第几段（偶数=A 奇数=B） */

/* AU push 诊断日志的限速时间戳（1 秒一行）。放在文件级而不是 cm_sess 里，
 * 因为它是纯诊断，不值得占用会话结构、也不该进统计 JSON。 */
static uint64_t g_diag_ms = 0;

/* 每帧 AU 指纹的诊断开关状态（0=未判定 1=关闭 2=记录中）。
 * 只看 1 秒限速那行日志分不清「这一秒里每帧都一样」还是「每帧都不一样」，
 * 所以要有一个逐帧的开关。 */
static int      g_auld = 0;

/* 在 push 成功之后调用，p/n 必须就是推给 appsrc 的那一份字节。 */
static void au_dump_hook(const unsigned char *p, int n, int key) {
    if (g_dump_state == 1) return;
    if (n <= 0 || !p) return;
    if (g_dump_state == 0) {
        FILE *sw = fopen(AU_DUMP_SWITCH, "r");
        if (!sw) { g_dump_state = 1; return; }   /* 没开关文件：永久关闭，零开销 */
        fclose(sw);
        g_dump_state = 2;
        CM_LOGW("AU dump enabled -> %s (start at first IDR, max %d frames / %u bytes)",
                AU_DUMP_FILE, AU_DUMP_MAX_FRAMES, (unsigned)AU_DUMP_MAX_BYTES);
    }
    if (g_dump_state != 2) return;
    /* ★ 只从关键帧开始：P 帧打头没有参考帧，ffmpeg 解不出来，判断会错。 */
    if (!g_dump_fp) {
        const char *path;
        if (!key) return;
        path = (g_dump_seg & 1) ? AU_DUMP_FILE_B : AU_DUMP_FILE_A;
        g_dump_fp = fopen(path, "wb");
        if (!g_dump_fp) {
            CM_LOGW("AU dump: cannot open %s, disabled", path);
            g_dump_state = 3;
            return;
        }
        g_dump_frames = 0;
        g_dump_bytes = 0;
        CM_LOGW("AU dump seg#%d: writing from IDR -> %s (%d bytes in first AU)",
                g_dump_seg, path, n);
    }
    if (fwrite(p, 1, (size_t)n, g_dump_fp) != (size_t)n) {
        CM_LOGW("AU dump: short write, closing");
        fclose(g_dump_fp);
        g_dump_fp = NULL;
        g_dump_state = 3;
        return;
    }
    g_dump_frames++;
    g_dump_bytes += (uint64_t)n;
    if (g_dump_frames >= AU_DUMP_MAX_FRAMES || g_dump_bytes >= AU_DUMP_MAX_BYTES) {
        const char *path = (g_dump_seg & 1) ? AU_DUMP_FILE_B : AU_DUMP_FILE_A;
        fclose(g_dump_fp);
        g_dump_fp = NULL;
        CM_LOGW("AU dump seg#%d done: %llu frames, %llu bytes -> %s "
                "(rolling, next IDR starts seg#%d)",
                g_dump_seg,
                (unsigned long long)g_dump_frames,
                (unsigned long long)g_dump_bytes, path, g_dump_seg + 1);
        g_dump_seg++;      /* 滚动：下一个 IDR 继续写另一个文件，永远保留最近 10 秒 */
    }
}

/* 把攒好的帧推给视频 box。
 *
 * ★ 这里现在承担三个「防残留/防绿屏」的职责，全部集中在这一处记账
 *   （skill: webrtc-realtime.md:264-266 明确要求记账只在一处做，否则
 *    FU-A start 与 flush 各记一次会把 kf 计数翻倍）：
 *
 *   1. 残缺 AU 一律不推。au_broken 置位表示这个访问单元缺了至少一个 RTP
 *      分片、或出现乱序/重复。把它推给解码器就是「上一帧马赛克残留」的
 *      直接成因 —— MPP 会拿旧参考帧补齐错误宏块，而且错误会污染参考帧，
 *      一直残留到下一个 IDR。
 *   2. 关键帧之前不推 P 帧。have_kf==0 说明这个会话还没有过任何完整 IDR，
 *      此时 P 帧引用的参考帧根本不存在，硬解出来的就是绿块/花屏
 *      （bug 4「终末地一连上就绿屏」的直接成因）。
 *   3. IDR 缺参数集时补插缓存。网关常见形态是「只有开局那个 STAP-A 带
 *      SPS+PPS，之后 IDR 全是裸 NAL」；一旦那个 STAP-A 丢了，或者新一局
 *      的 IDR 先到，解码器就没有参数集可用。
 */
static void flush_frame(cm_sess *s) {
    int key;
    const unsigned char *out_p;
    const unsigned char *base_p;
    int out_n;
    int base_n;
    int need_sps, need_pps;
    uint64_t now = cm_now_ms();

    if (!g_rtp.have_data || g_rtp.frame.len == 0) { rtp_reset_au(); return; }

    key = g_rtp.au_has_idr;

    /* --- 0.0) 头部宏块缺失：从一帧的中间开始收，整帧必须丢 ---
     *
     * note_slice() 记录了本 AU 见过的最小 first_mb。一帧完整图像必定从
     * first_mb==0 开始覆盖宏块；见不到 0 就说明我们从中间才开始收
     * （刚建连 / 刚从坏 AU reset / 前面几个 slice 全丢了）。前半部宏块
     * 永远补不回来 —— 那些 seq 根本没登记进 gap 表，NACK 也要不回来，
     * 所以必须 au_broken_fixable=0（不能被 步骤 0 的“已修复”分支清掉）。
     *
     * 这正是 VPU 复位（irq_status 0x001123）的触发条件：720p 一帧
     * 2400~3600 个宏块，只给后半部，mpp 越界。
     *
     * 用“最小值”而不是“先到的那个 slice”，是为了对乱序不敏感。 */
    if (g_rtp.au_slices > 0 && g_rtp.au_min_first_mb != 0 && !g_rtp.au_broken) {
        g_rtp.au_broken = 1;
        g_rtp.au_broken_fixable = 0;
        CM_LOGW("#%d AU starts at fm=%d (no slice 0), head macroblocks missing -> drop",
                s->id, g_rtp.au_min_first_mb);
    }

    /* --- 0) NACK 补洞成功：把「可修复」的损坏标记清掉 ---
     * au_broken_fixable 只在「缺口/丢 start」时置位；结构性损坏（STAP-A
     * 长度字段越界）置 0，那种情况补洞救不回来。 */
    if (g_rtp.au_broken && g_rtp.au_broken_fixable && g_rtp.au_missing == 0) {
        g_rtp.au_broken = 0;
        g_rtp.au_broken_fixable = 0;
        s->stats.vid_au_repaired++;
        CM_LOGI("#%d AU repaired by retransmissions (%llu bytes)",
                s->id, (unsigned long long)g_rtp.frame.len);
    }

    /* --- 0.5) IDR hold：给重传留一个落位窗口 ---
     *
     * 一个 AU 的分片是连着到的，marker 一到就该 flush；但被 NACK 点名的
     * 那几个包最快也要一个 RTT 才回来。IDR 丢一片整帧就废，所以这里单独
     * 压住 IDR_HOLD_MS 不放。**只对 IDR 生效**：P 帧压 30ms 是纯延迟，
     * 丢一帧才 33ms，不值。au_hold_state：0=没挂起 1=挂起中 2=已到期放行。 */
    /* 已经挂起且还没到期：任何路径都不许把它放掉（含 join_tick 的超时兜底、
     * hold 期间到达的 AU 边界）。到期由 cm_rtp_flush_held 放行。 */
    if (g_rtp.au_hold_state == 1 && now < g_rtp.au_hold_until_ms) return;

    if (key && g_rtp.au_broken && g_rtp.au_hold_state == 0) {
        g_rtp.au_hold_state = 1;
        g_rtp.au_hold_until_ms = now + IDR_HOLD_MS;
        /* L1：升到 LOGI。这行是「IDR 正在等重传」的唯一信号，
         * 默认 log_level=3（WARN）时 CM_LOGD 不落盘，真机就完全看不到
         * 重传窗口有没有在起作用。每 IDR 最多一行，不会刷屏。 */
        CM_LOGI("#%d IDR AU incomplete (missing=%d), hold %dms for NACK retransmits",
                s->id, g_rtp.au_missing, IDR_HOLD_MS);
        return; /* 保留 AU 状态，等 cm_rtp_flush_held 或补洞完成 */
    }

    /* --- 1) 残缺 AU --- */
    if (g_rtp.au_broken) {
        /* ★ 2026-11-18：这里打一行「缺了哪几片」。
         * 修复前这些 AU 会被 gap_drop 的语义混用误判成「已补好」直接推进
         * 解码器，于是没人能看到 missing 到底缺在哪 —— 用户只看到马赛克。
         * 现在它会真的走到这里被丢掉，日志里带 seq 明细才能复盘。 */
        char missbuf[96];
        s->stats.vid_au_drop++;
        if (key) {
            /* 坏掉的是 IDR：参考帧链从头就断了，必须清零重来。
             * （这是唯一「必须清 have_kf」的情况之一。） */
            s->have_kf = 0;
            s->kf_starve_ms = 0;
            s->relax_until_ms = 0;   /* P1-7：重新回到「等 IDR」，放行期限作废 */
            g_rtp.drop_streak = 0;
            CM_LOGW("#%d drop broken IDR AU (%llu bytes, missing=%d [%s]) -> request new IDR",
                    s->id, (unsigned long long)g_rtp.frame.len, g_rtp.au_missing,
                    au_miss_list(missbuf, sizeof(missbuf), 8));
            kf_request(s, "broken IDR");
        } else {
            /* ★ 坏掉的是 P 帧 —— 这是本轮最重要的语义修正。
             *
             * 旧行为：任何残缺 AU 都 drop_streak++，连续 3 个就 have_kf=0，
             * 于是后面所有正常 P 帧被闸门丢掉。真机数据（2026-11-13 高铁）：
             *   auDrop=401 / gateDrop=15511  → 平均每个坏 AU 赔掉 39 个 P 帧。
             *
             * 为什么不该一刀切：解码器手里的参考帧仍然有效，丢一帧 P 只损失
             * 33ms，下一个 P 帧用更旧的参考帧照样能解（H.264 允许前向参考），
             * 画面只会小幅卡一下。把 have_kf 清掉的代价是把后面几十帧全扔了，
             * 用户看到的是「卡死」而不是「顿一下」。
             *
             * 只有**连续**丢到 DROP_STREAK_FORCE_KF 个 P 帧 AU，才说明参考帧
             * 链真的接不上（每个坏帧都在旧参考帧上累积误差），此时才降级等 IDR。 */
            g_rtp.drop_streak++;
            /* L1：升到 LOGI（弱网下这是判断「画面为什么卡一下」的主信号），
             * 但要限速 —— 5~8% 丢包时每秒可能好几条。前 LOSS_LOG_MAX 条全打，
             * 之后每 100 次打一条，保证「有数据可看」又不刷爆 /userdata。 */
            s->stats.vid_p_drop++;
            if (s->stats.vid_p_drop <= LOSS_LOG_MAX ||
                (s->stats.vid_p_drop % 100u) == 0) {
                CM_LOGI("#%d drop broken P AU (%llu bytes, missing=%d [%s], streak=%d, "
                        "total=%llu%s)",
                        s->id, (unsigned long long)g_rtp.frame.len, g_rtp.au_missing,
                        au_miss_list(missbuf, sizeof(missbuf), 8),
                        g_rtp.drop_streak,
                        (unsigned long long)s->stats.vid_p_drop,
                        s->have_kf ? "" : ", already waiting IDR");
            }
            if (s->have_kf && g_rtp.drop_streak >= DROP_STREAK_FORCE_KF) {
                s->have_kf = 0;
                s->kf_starve_ms = 0;
                s->relax_until_ms = 0;   /* P1-7：同上 */
                kf_request(s, "consecutive P AU drops");
            }
        }
        rtp_reset_au();
        return;
    }

    /* --- 只含参数集、不含切片的 AU：不当作一帧推 --- */
    if (!g_rtp.au_has_slice) {
        CM_LOGD("#%d parameter-set-only AU (%llu bytes), cached", s->id,
                (unsigned long long)g_rtp.frame.len);
        rtp_reset_au();
        return;
    }

    /* --- 3) 非关键帧且还没有过 IDR：闸门丢弃，但有时间上限 ---
     *
     * 2026-11-13 高铁现场：「网关不理 PLI」这个判断被推翻了 —— kfReq=468 说明
     * PLI 一直在发，是每个 IDR 都被丢包打碎。于是「宁可冻结」变成「永久冻结」，
     * 用户报「画面停了」。
     *
     * 现在的取舍变成：冻结有上限。连续 IDR_STARVE_RELAX_MS 拿不到任何 IDR，
     * 就放行 P 帧（接受花屏），并置 have_kf=1 避免下一秒又锁回去。花屏会被
     * 下一个 IDR 自愈，冻结不会。 */
    /* --- P1-7 重新收紧：饥饿放行已过期仍无 IDR，重新关闸 ---
     *
     * 放行是用花屏换「画面在动」。但它只能是**有限期**的交易：
     * 若网关此后一直只发完整的 P 帧，have_kf 就永远是 1，
     * 闸门永久打开 → 持续花屏（bug4 的形态回归，只是不冻结）。
     * 到期就关闸并补一次 PLI，让下一轮饥饿计时重新起算。 */
    if (!key && s->have_kf && s->relax_until_ms &&
        now > s->relax_until_ms && (now - s->relax_until_ms) >= 0) {
        s->have_kf = 0;
        s->relax_until_ms = 0;
        s->kf_starve_ms = 0;
        CM_LOGW("#%d relax window %.0fs expired without IDR, re-closing gate",
                s->id, (double)(RELAX_RESET_MS) / 1000.0);
        kf_request(s, "relax window expired");
    }

    if (!key && !s->have_kf) {
        if (s->kf_starve_ms && now > s->kf_starve_ms &&
            (now - s->kf_starve_ms) >= IDR_STARVE_RELAX_MS) {
            /* ★ 开局硬门槛：还没收到过 SPS/PPS 时绝不 relax 放行裸 P 帧
             * （推给 h264parse 只会被全部丢弃且误置 video_ok=1 / have_kf=1）。 */
            if (!g_rtp.sps_ok || !g_rtp.pps_ok) {
                if (s->policy_giveups < POLICY_MAX_GIVEUPS) {
                    s->stats.vid_relax_dropped++;
                    if (!s->policy_gave_up) {
                        s->policy_gave_up = 1;
                        s->policy_giveups++;
                        s->last_giveup_ms = now;
                        CM_LOGW("#%d startup IDR+SPSPPS starvation %.1fs: "
                                "refuse pushing raw P without params, ask JS to switch session (%d/%d)",
                                s->id, (double)(IDR_STARVE_RELAX_MS) / 1000.0,
                                s->policy_giveups, POLICY_MAX_GIVEUPS);
                        cm_emit(s, "{\"t\":\"error\",\"msg\":\"need fresh IDR\",\"code\":-8}");
                    }
                    s->stats.vid_gate_drop++;
                    g_rtp.drop_streak++;
                    rtp_reset_au();
                    return;
                }
            }
            /* ★ 开局尚未收到任何完整 IDR（kf_count == 0）时，MPP DPB 中完全没有参考帧，
             * 放行 P 帧必然导致全屏严重像素残留：此时优先向 JS 要一次新会话拿干净开局 IDR，
             * 受 POLICY_MAX_GIVEUPS 上限保护不会死循环。 */
            if (s->kf_count == 0 && s->policy_giveups < POLICY_MAX_GIVEUPS) {
                s->stats.vid_relax_dropped++;
                if (!s->policy_gave_up) {
                    s->policy_gave_up = 1;
                    s->policy_giveups++;
                    s->last_giveup_ms = now;
                    CM_LOGW("#%d initial IDR starvation %.1fs (no reference frame yet): "
                            "keep gate closed to avoid startup artifacts, ask JS to switch session (%d/%d)",
                            s->id, (double)(IDR_STARVE_RELAX_MS) / 1000.0,
                            s->policy_giveups, POLICY_MAX_GIVEUPS);
                    cm_emit(s, "{\"t\":\"error\",\"msg\":\"need fresh IDR\",\"code\":-8}");
                }
                s->stats.vid_gate_drop++;
                g_rtp.drop_streak++;
                rtp_reset_au();
                return;
            }
            /* ★★ 网络波动策略在这里分叉（cm_cfg.policy，见 cm_session.h）★★
             *
             * 共同事实（2026-11-15 真机定案）：网关对一个会话的 IDR 周期可以
             * 长达 604 秒、对 PLI 零响应（整局 506 条 PLI，recov=0）、对 NACK
             * 不重传（9 条 NACK，recov=0）。所以「拿不到 IDR」不是暂时状态，
             * 而是一个可能持续十分钟的常态。此时只剩两种消费同一份码流的方式：
             *
             *   流畅优先（policy=0）：放行 P 帧。画面继续动，但参考帧是残缺的，
             *     错块会一直残留到下一个 IDR —— 这就是用户说的「马赛克残留」。
             *   画质优先（policy=1）：绝不放行。宁可冻着等 IDR，同时发一次
             *     code:-8 通知 JS 立刻换会话（新会话必定给新 IDR，约 5 秒出画、
             *     对局进度不丢）。用户接受的代价是换会话瞬间闪黑 1~2 秒。
             *
             * 画质优先下**不能只发一次就完事**：JS 侧换会话从「判定 → 建连 →
             * 首帧」要几秒，这期间每分钟会有约 30 个 P 帧走到这里。所以用
             * policy_gave_up 保证每段饥饿只发一条事件（否则 JS 的 stallTries
             * 会被瞬间吃满，直接从 L2 跳到放弃）；标记在 mark_keyframe() 里复位。 */
            /* ★ 2026-11-18：画质优先不再允许无限换会话。
             * 见 POLICY_MAX_GIVEUPS 的注释（evening.log 的 24 连换）。 */
            if (s->cfg.policy && s->policy_giveups < POLICY_MAX_GIVEUPS) {
                s->stats.vid_relax_dropped++;
                if (!s->policy_gave_up) {
                    s->policy_gave_up = 1;
                    s->policy_giveups++;
                    s->last_giveup_ms = now;
                    CM_LOGW("#%d IDR starvation %.1fs under quality-first policy: "
                            "keep gate closed (no artifacts), ask JS to switch session "
                            "(giveup %d/%d)",
                            s->id, (double)(IDR_STARVE_RELAX_MS) / 1000.0,
                            s->policy_giveups, POLICY_MAX_GIVEUPS);
                    cm_emit(s, "{\"t\":\"error\",\"msg\":\"need fresh IDR\",\"code\":-8}");
                }
                s->stats.vid_gate_drop++;
                g_rtp.drop_streak++;
                rtp_reset_au();
                return;
            }
            if (s->cfg.policy) {
                /* 连续 POLICY_MAX_GIVEUPS 次换会话都没换来任何 IDR：
                 * 继续换只会让用户每 3 秒重连一次，不如放行 P 帧让他能玩。
                 * 这里只打一次（policy_gave_up 复用为「已警告过」标记）。 */
                s->stats.vid_policy_degrade++;
                if (!s->policy_gave_up) {
                    s->policy_gave_up = 1;
                    CM_LOGW("#%d quality-first gave up after %d session switches "
                            "without any IDR: degrading to smoother behavior "
                            "(accept artifacts instead of reconnecting forever)",
                            s->id, s->policy_giveups);
                }
            }
            s->stats.vid_relax++;
            s->have_kf = 1;           /* 开门：后续 P 帧不再走闸门 */
            s->last_kf_ms = now;      /* 假装刚有过关键帧，避免 cm_kf_tick 立刻又刷 PLI */
            s->kf_starve_ms = 0;
            /* P1-7：记下收紧期限，到期仍无 IDR 就重新关闸 */
            s->relax_until_ms = now + RELAX_RESET_MS;
            CM_LOGW("#%d IDR starvation %.1fs, relaxing gate (accept artifacts until "
                    "next IDR, re-close in %.0fs)", s->id,
                    (double)(IDR_STARVE_RELAX_MS) / 1000.0,
                    (double)(RELAX_RESET_MS) / 1000.0);
            /* 不 return：这一帧照常往下推 */
        } else {
            if (!s->kf_starve_ms) {
                s->kf_starve_ms = now;
                CM_LOGI("#%d waiting for first IDR, dropping P frames", s->id);
                kf_request(s, "no keyframe yet");
            }
            s->stats.vid_gate_drop++;
            g_rtp.drop_streak++;
            rtp_reset_au();
            return;
        }
    }

    /* --- 2) 重传包补洞之后按 seq 重排 ---
     *
     * 正常情况（没有重传）分段表天然有序，直接用 frame，零开销。
     * 一旦有包是补洞来的（晚于后面分片到达），就必须按 seq 重排，
     * 否则解码器拿到乱序分片 = 花屏。
     *
     * 用插入排序而不是 qsort：段数 ≤512 且绝大多数 AU 根本进不来这里
     * （ordered=1 走快路径），插入排序对「几乎有序」的输入是最优的。
     *
     * ★ 顺序很重要：**必须先重排、后注入 SPS/PPS**。
     * 旧代码是先注入（写 au_out = sps+pps+frame）再重排（把 out_p 换成
     * au_sorted，而 au_sorted 只由 segs[] 拼成、不含注入的 SPS/PPS），
     * 于是「既补了洞又缺参数集」的 IDR 会**把刚注入的参数集丢掉**，
     * 裸 IDR 进解码器 —— 真机表现是 spsInject 计数在涨、画面却全黑。 */
    base_p = g_rtp.frame.p;
    base_n = (int)g_rtp.frame.len;
    if (!g_rtp.seg_ordered && g_rtp.seg_n > 1 && !g_rtp.seg_overflow) {
        int idx[AU_SEG_MAX];
        int i, j, k;
        for (i = 0; i < g_rtp.seg_n; i++) idx[i] = i;
        for (i = 1; i < g_rtp.seg_n; i++) {
            int cur = idx[i];
            j = i - 1;
            while (j >= 0 &&
                   (int16_t)(g_rtp.segs[idx[j]].seq - g_rtp.segs[cur].seq) > 0) {
                idx[j + 1] = idx[j];
                j--;
            }
            idx[j + 1] = cur;
        }
        cm_buf_reset(&g_rtp.au_sorted);
        for (k = 0; k < g_rtp.seg_n; k++) {
            int t = idx[k];
            /* ★ L6 修正（REVIEW-report L6）：旧代码不检查返回值。
             * cm_buf_put 失败（内存不足 / reserve 扩容失败）时 au_sorted 里
             * 只会留下**前面几段**，而旧代码的 `if (au_sorted.len > 0)`
             * 照样把它当成完整 AU 推给解码器 —— 推半截 AU 比整帧丢弃更糟：
             * 解码器会用这个截断帧污染参考帧，正是 bug3「马赛克残留」的
             * 成因形态。现在任一 put 失败就整帧走丢弃路径。 */
            if (cm_buf_put(&g_rtp.au_sorted, g_rtp.frame.p + g_rtp.segs[t].off,
                           (size_t)g_rtp.segs[t].len) != 0) {
                break;  /* k < seg_n 即为失败标志（正常结束是 k == seg_n） */
            }
        }
        if (k < g_rtp.seg_n) {
            /* 丢弃路径：不推、不计 frames，只记 au_drop 并复位 AU 状态。
             * 置 au_broken 只为让诊断看得出这帧是坏的（马上就 reset 了）。 */
            g_rtp.au_broken = 1;
            s->stats.vid_au_drop++;
            CM_LOGW("#%d AU resequence failed (buffer alloc), drop AU "
                    "(%llu bytes, segs=%d)", s->id,
                    (unsigned long long)g_rtp.frame.len, g_rtp.seg_n);
            rtp_reset_au();
            return;
        }
        if (g_rtp.au_sorted.len > 0) {
            base_p = g_rtp.au_sorted.p;
            base_n = (int)g_rtp.au_sorted.len;
            /* L1：升到 LOGI —— 说明 NACK 真的把乱序分片补回来了（重排生效）。 */
            CM_LOGI("#%d AU resequenced (%d segs, retransmits filled holes)",
                    s->id, g_rtp.seg_n);
        }
    }

    /* --- 3) 缺参数集时补插（在重排之后做，否则会被重排覆盖）---
     *
     * ★ 2026-11-17 校园网现场修正：注入条件从 `if (key)` 放宽到
     *   「key 帧，或者本会话还没往下游推过任何参数集」。
     *
     * 旧行为只在 IDR 上注入，理由是「P 帧带 SPS/PPS 会让 h264parse 反复
     * 重新协商」。那个理由成立于 format=time 时代 —— 我们每个 buffer 就是
     * 一个 AU，h264parse 原样转发，P 帧确实不该带头。
     *
     * v1.3.6 为解决时间轴断裂改成 format=bytes 之后，语义变了：h264parse
     * 自己重新扫描 start code 分帧，并且**必须先见到 SPS/PPS 才能协商出
     * src pad 的 caps**。校园网现场（campus1.log 的 #2/#4/#6/#10）正是
     * 「整局没有 IDR → 闸门 4 秒后放开 → 第一条推出去的是裸 P 帧」，
     * 于是 h264parse 永远等不到参数集，parsed/vdecin/decoded/shown 全程 0，
     * 画面一次都没出现过。
     *
     * 所以：只要没推过参数集，任何一帧都补。推过一次之后回到旧规则，
     * 只有 IDR 才补（避免每帧重复 SPS/PPS 触发反复重协商）。 */
    out_p = base_p;
    out_n = base_n;
    if (key || !s->params_pushed) {
        need_sps = !g_rtp.au_has_sps && g_rtp.sps_ok;
        need_pps = !g_rtp.au_has_pps && g_rtp.pps_ok;
        if (need_sps || need_pps) {
            cm_buf_reset(&g_rtp.au_out);
            if (need_sps) cm_buf_put(&g_rtp.au_out, g_rtp.sps.p, g_rtp.sps.len);
            if (need_pps) cm_buf_put(&g_rtp.au_out, g_rtp.pps.p, g_rtp.pps.len);
            if (cm_buf_put(&g_rtp.au_out, base_p, (size_t)base_n) < 0) {
                CM_LOGW("#%d failed to inject SPS/PPS, pushing raw AU", s->id);
                cm_buf_reset(&g_rtp.au_out);
            } else {
                out_p = g_rtp.au_out.p;
                out_n = (int)g_rtp.au_out.len;
                s->stats.vid_sps_inject++;
                s->params_pushed = 1;
                CM_LOGI("#%d %s without %s%s, injected cached parameter sets "
                        "(sps=%dB pps=%dB au=%dB)",
                        s->id, key ? "IDR" : "first AU",
                        need_sps ? "SPS" : "", need_pps ? "PPS" : "",
                        (int)g_rtp.sps.len, (int)g_rtp.pps.len, base_n);
            }
        } else if (g_rtp.au_has_sps && g_rtp.au_has_pps) {
            s->params_pushed = 1;
        }
    } else if (g_rtp.au_has_sps || g_rtp.au_has_pps) {
        /* AU 自带参数集（网关开局那个 STAP-A 就在这一帧里）：即使不是 key
         * 也说明下游已经拿到过参数集，别再重复注入。 */
        s->params_pushed = 1;
    }

    /* ★ 修复 Bug D：只在**真正要推给解码器**的帧上检查 frame_num 连续性。
     * 旧代码在收包解析 slice 头时就调用 note_frame_num()，若该帧随后因残缺/重排被丢弃，
     * prev_frame_num 已经被提前推进，导致下一帧推给解码器时完全看不出参考帧断档。 */
    if (g_rtp.au_frame_num >= 0) {
        note_frame_num(s, key, g_rtp.au_frame_num);
        if (!key && s->cfg.policy && !s->have_kf) {
            /* 画质优先档刚检出整帧丢失并关闸：这一帧也不推，防止污染参考帧 */
            s->stats.vid_gate_drop++;
            rtp_reset_au();
            return;
        }
    }

    if (key) mark_keyframe(s);

    /* gst_mu 保护：JS 线程的 setVideoVisible(0/1) 会 set_rect 甚至销毁重建 vbox，
     * 收包线程这时正好在 push —— 不加锁就是 use-after-free。 */
    pthread_mutex_lock(&s->gst_mu);
    if (s->vbox) {
        if (cm_box_push(s->vbox, out_p, out_n,
                        (uint64_t)g_rtp.last_ts * 1000000ULL / 90, key) == 0) {
            s->stats.frames++;
            g_rtp.drop_streak = 0;  /* 成功推了一帧：连续丢计数归零 */
            s->kf_starve_ms = 0;
            if (!s->video_ok) {
                s->video_ok = 1;
                CM_LOGI("#%d first video frame pushed (%d bytes, %dx%d, key=%d)",
                        s->id, out_n, s->video_w, s->video_h, key);
            }
            /* ★ 诊断（1 秒限速）：把「实际推给 appsrc 的东西」记下来。
             * 终末地全黑时要分清「码流坏」还是「mppvideodec 坏」，靠的就是这行
             * + au.h264 dump。参数集 hex 只打前 8 字节，足够人工比对是不是
             * 67/68 开头的合法 SPS/PPS（67=nal 7+SPS，68=nal 8+PPS）。 */
            if (g_diag_ms == 0 || now > g_diag_ms) {
                g_diag_ms = now + 1000;
                CM_LOGI("#%d AU push key=%d bytes=%d sps=%d pps=%d inject=%llu "
                        "reseq=%d segs=%d broken=%d missing=%d "
                        "sps.len=%d sps[0..7]=%02x%02x%02x%02x%02x%02x%02x%02x "
                        "pps.len=%d pps[0..7]=%02x%02x%02x%02x%02x%02x%02x%02x",
                        s->id, key, out_n,
                        g_rtp.au_has_sps, g_rtp.au_has_pps,
                        (unsigned long long)s->stats.vid_sps_inject,
                        g_rtp.seg_ordered ? 0 : 1, g_rtp.seg_n,
                        g_rtp.au_broken, g_rtp.au_missing,
                        (int)g_rtp.sps.len,
                        g_rtp.sps.len > 0 ? g_rtp.sps.p[0] : 0,
                        g_rtp.sps.len > 1 ? g_rtp.sps.p[1] : 0,
                        g_rtp.sps.len > 2 ? g_rtp.sps.p[2] : 0,
                        g_rtp.sps.len > 3 ? g_rtp.sps.p[3] : 0,
                        g_rtp.sps.len > 4 ? g_rtp.sps.p[4] : 0,
                        g_rtp.sps.len > 5 ? g_rtp.sps.p[5] : 0,
                        g_rtp.sps.len > 6 ? g_rtp.sps.p[6] : 0,
                        g_rtp.sps.len > 7 ? g_rtp.sps.p[7] : 0,
                        (int)g_rtp.pps.len,
                        g_rtp.pps.len > 0 ? g_rtp.pps.p[0] : 0,
                        g_rtp.pps.len > 1 ? g_rtp.pps.p[1] : 0,
                        g_rtp.pps.len > 2 ? g_rtp.pps.p[2] : 0,
                        g_rtp.pps.len > 3 ? g_rtp.pps.p[3] : 0,
                        g_rtp.pps.len > 4 ? g_rtp.pps.p[4] : 0,
                        g_rtp.pps.len > 5 ? g_rtp.pps.p[5] : 0,
                        g_rtp.pps.len > 6 ? g_rtp.pps.p[6] : 0,
                        g_rtp.pps.len > 7 ? g_rtp.pps.p[7] : 0);
            }
            /* ★ 每帧 AU 指纹（开关 /userdisk/miniapp/data/auld.txt）。
             * 目的：区分两种"平面纹丝不动"——
             *   a) 码流每帧都不同，但视频平面 md5 一直不变 → 残差没被应用，
             *      问题在 mppvideodec（参考链坏了、错误掩盖吐同一张图）；
             *   b) 码流本身也每帧相同 → 源侧就是静止的（游戏卡在加载页）。
             * 用 FNV-1a 64 位当指纹：零依赖、够短、整数运算，3000 行也不拖速度。 */
            if (g_auld == 0) {
                FILE *sw = fopen("/userdisk/miniapp/data/auld.txt", "r");
                if (sw) { fclose(sw); g_auld = 2; }
                else g_auld = 1;
            }
            if (g_auld == 2) {
                uint64_t h = 1469598103934665603ULL;
                int i;
                for (i = 0; i < out_n; i++) { h ^= out_p[i]; h *= 1099511628211ULL; }
                CM_LOGI("#%d AULD t=%llu n=%d key=%d h=%016llx",
                        s->id, (unsigned long long)now, out_n, key,
                        (unsigned long long)h);
            }
            /* ★ AU dump：传的是刚推给 appsrc 的同一份字节（含注入的 SPS/PPS） */
            au_dump_hook(out_p, out_n, key);
        } else {
            CM_LOGW("#%d appsrc push failed", s->id);
        }
    }
    pthread_mutex_unlock(&s->gst_mu);
    s->stats.nal_out++;
    rtp_reset_au();
    emit_media_if_needed(s);
}

/* hold 窗口到期：把挂起的 IDR AU 放行（该坏就坏，但画面不能停在这儿）。
 * 由 cm_media.c 的主循环每轮调一次（20ms 粒度足够）。 */
void cm_rtp_flush_held(cm_sess *s) {
    uint64_t now;
    if (!s) return;
    now = cm_now_ms();
    pthread_mutex_lock(&g_rtp_mu);
    if (g_rtp.au_hold_state == 1 && now > g_rtp.au_hold_until_ms &&
        (now - g_rtp.au_hold_until_ms) >= 0) {
        g_rtp.au_hold_state = 2;  /* 已到期：flush_frame 不再重复挂起 */
        g_rtp.au_hold_until_ms = 0;
        flush_frame(s);
    }
    pthread_mutex_unlock(&g_rtp_mu);
}

/* 把一个分片登记进当前 AU 的分片表（NACK 补洞后按 seq 重排要用）。
 * off 是该分片在 frame 缓冲里的起始偏移，len 是它的字节数。 */
static void au_seg_add(uint16_t seq, uint32_t off, uint32_t len) {
    int n = g_rtp.seg_n;
    if (n >= AU_SEG_MAX) {
        /* 表满：这个 AU 的分片数超了 AU_SEG_MAX（512）。
         *
         * ★ 这里绝不能只置 seg_ordered=0 —— 那样 flush 会走重排路径，
         * 而重排只输出 segs[] 里登记过的段，**后面这几十个分片会被静默
         * 截断**，等于把一个缺小半个画面的 IDR 送进解码器（比整帧丢更糟：
         * 解码器会用坏帧污染参考帧，正是 bug3/bug4 的症状）。
         *
         * 正确做法：单独记 seg_overflow，flush 时**放弃重排**、直接用 frame
         * 原始内容。frame 里仍然包含全部分片（annexb_put 是独立于本表的），
         * 只是补洞包的插入顺序无法修正 —— 最坏是这一帧花一下，不会截断。
         * 未补洞时 frame 本来就是 seq 顺序，所以绝大多数情况下完全无损。 */
        g_rtp.seg_overflow = 1;
        return;
    }
    /* 正常前进时 seq 递增，seg_ordered 保持 1；一旦发现倒退就置 0。 */
    if (n > 0) {
        int16_t d = (int16_t)(seq - g_rtp.segs[n - 1].seq);
        if (d <= 0) g_rtp.seg_ordered = 0;
    }
    g_rtp.segs[n].seq = seq;
    g_rtp.segs[n].off = off;
    g_rtp.segs[n].len = len;
    g_rtp.seg_n = n + 1;
    if (!g_rtp.au_have_range) {
        g_rtp.au_have_range = 1;
        g_rtp.au_first_seq = seq;
        g_rtp.au_last_seq = seq;
    } else {
        if ((int16_t)(seq - g_rtp.au_first_seq) < 0) g_rtp.au_first_seq = seq;
        if ((int16_t)(seq - g_rtp.au_last_seq) > 0) g_rtp.au_last_seq = seq;
    }
}

/* 把「自 au_start_ms 起登记的缺口」升级成 IDR 优先级。
 *
 * 为什么需要这一步：缺口是在丢包那一刻登记的，那时我们往往还没看到
 * 这个 AU 的 IDR 标识（缺口可能就是 AU 的头几个包）。等 FU-A start 到了、
 * 发现 typ==5，才知道「刚才丢的是关键帧的分片」—— 这时必须把优先级提上来，
 * 否则重传预算会被一堆无关紧要的 P 帧缺口抢走。 */
static void gap_upgrade_since(uint64_t since_ms) {
    int i;
    for (i = 0; i < g_rtp.gap_n; i++) {
        if (g_rtp.gaps[i].t_ms >= since_ms) g_rtp.gaps[i].prio = NACK_PRIO_IDR;
    }
}

/* 查这个 seq 是不是我们在等重传的包；是就摘掉（缺口表 + AU 缺失表都摘）
 * 并返回 1。用它区分「重传包」和「真乱序」—— 前者要收下，后者必须丢。 */
static int gap_contains(uint16_t seq) {
    int i;
    for (i = 0; i < g_rtp.gap_n; i++) {
        if (g_rtp.gaps[i].seq == seq) return 1;
    }
    return 0;
}

/* 只查询、不修改。真正的摘除推迟到「归属校验通过」之后再做 ——
 * 否则一个不属于当前 AU 的迟到包会先把 au_missing 减掉再被拒，
 * 等于凭空「补上一片」，正是本文件 2026-11-18 修的那类错误。 */
static int au_miss_contains(uint16_t seq) {
    int i;
    for (i = 0; i < g_rtp.au_missing; i++) {
        if (g_rtp.au_miss[i] == seq) return 1;
    }
    return 0;
}
/* 正常包走 note_slice 判边界；晚到重传分片属于当前 AU，只补登记切片信息不触发 flush。 */
static int note_slice_pkt(int ok, int fm) {
    if (!g_rtp.pkt_is_rtx) return note_slice(ok, fm);
    if (ok) {
        if (g_rtp.au_slices == 0 || fm < g_rtp.au_min_first_mb) {
            g_rtp.au_min_first_mb = fm;
        }
        g_rtp.au_slices++;
        if (g_rtp.au_slices > 1) g_rtp.au_multislice = 1;
    } else {
        note_slice(0, 0);
    }
    return 0;
}

/* 返回 1 = 实际向 g_rtp.frame 追加了 payload；0 = 未追加（被丢弃/忽略/写失败）。 */
static int handle_h264(cm_sess *s, const unsigned char *p, int n, int marker, uint16_t seq) {
    int nal_type;
    if (n < 1) return 0;

    /* --- hold 闸门：IDR 挂着等重传时，只允许重传包进来 ---
     *
     * 旧实现的 bug（2026-11-16 现场定案）：flush_frame 把残缺 IDR 挂起后，
     * 下一帧的第一个 slice 一到就会走 au_flush_boundary / FU-A start 的
     * 「强制放行」分支，于是 hold 窗口在一帧之内（16.7~33ms）就被捅穿，
     * 日志里 hold 与 drop 永远是相邻两行 —— 窗口等于 0，NACK 补回来的包
     * 永远赶不上。
     *
     * 现在改成「hold 期间新图像的包一律不进 AU」：既不 append（避免把两帧
     * 拼成畸形 AU 送进解码器），也不 reset（避免把还在路上的重传包丢掉）。
     * 到期由 cm_rtp_flush_held 统一放行：补上了就推，没补上就当坏 IDR 丢。
     * 被丢弃的包不需要额外要：flush 之后的闸门会重新走 PLI 流程。 */
    if (g_rtp.au_hold_state == 1 && !g_rtp.pkt_is_rtx) {
        /* 例外：如果来的正是一个**新的 IDR 起点**（网关回应了我们的 PLI），
         * 它比「等一片重传」值钱得多 —— 立刻放弃挂起的坏 IDR，改用新 IDR。
         * 判据只需看 NAL 头：单 NAL 的 type 5，或 FU-A start 且 inner type 5。
         * （hold 期间当前 AU 一定是那个坏 IDR，所以 type 5 必然是「新的」。） */
        int fresh_idr = 0;
        int nt = p[0] & 0x1F;
        if (nt == 28) {
            if (n >= 2 && (p[1] & 0x80) && ((p[1] & 0x1F) == 5)) fresh_idr = 1;
        } else if (nt == 5) {
            fresh_idr = 1;
        }
        if (fresh_idr) {
            CM_LOGI("#%d new IDR arrived during IDR hold, dropping the broken one instead of waiting",
                    s->id);
            g_rtp.au_hold_state = 2;
            g_rtp.au_hold_until_ms = 0;
            rtp_reset_au();
            /* 落到下面正常入帧路径 */
        } else {
            g_rtp.au_hold_drop++;
            if (g_rtp.au_hold_drop == 1 || (g_rtp.au_hold_drop % 100u) == 0) {
                CM_LOGI("#%d IDR hold: dropped %llu new-AU pkt(s) waiting for retransmits",
                        s->id, (unsigned long long)g_rtp.au_hold_drop);
            }
            return 0;
        }
    }

    nal_type = p[0] & 0x1F;

    if (nal_type == 24) { /* STAP-A */
        int o = 1;
        int added = 0;
        /* ★ F1 附带修正：STAP-A 分支以前从不设置 au_start_ms，于是
         * gap_upgrade_since(au_start_ms) 用的是**别的 AU 残留的旧时刻**
         * （或者 0，导致 sha 全部通过、把无关缺口升成 IDR 优先级）。
         * AU 起点应该在第一个见到参数集/切片的包上就打戳。 */
        if (!g_rtp.au_start_ms) g_rtp.au_start_ms = cm_now_ms();
        while (o + 2 <= n) {
            int sz = (p[o] << 8) | p[o + 1];
            int t;
            o += 2;
            if (sz <= 0 || o + sz > n) {
                /* STAP-A 内部长度字段越界 = 这个聚合包本身坏了。
                 * ★ 这是**结构性损坏**，重传也补不回来：必须显式把
                 * au_broken_fixable 清 0，否则会继承上一帧丢包留下的 1，
                 * 让 flush_frame 的「补洞成功」判据（broken && fixable &&
                 * missing==0）误判成已修复，把截断的 AU 推给解码器。 */
                g_rtp.au_broken = 1;
                g_rtp.au_broken_fixable = 0;
                break;
            }
            t = p[o] & 0x1F;
            if (t == 7) {
                int w = 0, h = 0, prof = 0, lev = 0, l2 = 0;
                if (sps_parse_size(p + o, sz, &w, &h, &prof, &lev, &l2) == 0) {
                    note_sps(s, w, h, prof, lev, l2);
                }
            }
            if (t == 7 || t == 8) cache_param_set(p + o, sz);
            if (t == 1 || t == 5) {
                int fm = 0, st = 0, fnum = -1;
                int ok = (slice_parse(p + o, sz, &fm, &st, g_rtp.log2_fn, &fnum) == 0);
                /* ★ 多 slice 修复：STAP-A 里如果出现「新图像的第一个 slice」，
                 * 先把正在攒的 AU 放出去，避免两帧拼成一个 AU。 */
                if (note_slice_pkt(ok, fm)) {
                    au_flush_boundary(s);
                    if (g_rtp.au_hold_state == 1) {
                        if (t == 5) {
                            g_rtp.au_hold_state = 2;
                            g_rtp.au_hold_until_ms = 0;
                            rtp_reset_au();
                        } else {
                            g_rtp.au_hold_drop++;
                            return added;
                        }
                    }
                    note_slice(ok, fm);   /* 复位后重新登记 */
                }
                if (ok && fm == 0 && fnum >= 0) g_rtp.au_frame_num = fnum;
                g_rtp.au_has_slice = 1;
            }
            if (t == 5) g_rtp.au_has_idr = 1;
            {
                /* 与单 NAL 分支同一套规则：参数集一律入帧（同时 cache），
                 * au_has_sps/pps 只在真的写进去时置位。为什么不丢弃帧中重复
                 * 参数集，见单 NAL 分支那段注释。 */
                uint32_t off = (uint32_t)g_rtp.frame.len;
                if (annexb_put(&g_rtp.frame, p + o, sz) == 0) {
                    au_seg_add(seq, off, 4u + (uint32_t)sz);
                    if (t == 7) g_rtp.au_has_sps = 1;
                    else if (t == 8) g_rtp.au_has_pps = 1;
                    added = 1;
                    g_rtp.have_data = 1;
                }
            }
            o += sz;
        }
        /* STAP-A 自带 SPS/PPS 时说明它是关键帧的开头，给它对应的缺口升级优先级 */
        if (g_rtp.au_has_idr || g_rtp.au_has_sps || g_rtp.au_has_pps) {
            gap_upgrade_since(g_rtp.au_start_ms);
        }
        /* ★ 这里原来是 `if (marker) flush_frame(s, 1);` —— 把**任何** STAP-A
         * 都当关键帧。于是只含 SPS/PPS/SEI 的 STAP-A 也会 mark_keyframe()
         * 刷新 last_kf_ms，cm_kf_tick 就以为「关键帧还新鲜」而不补 PLI，
         * 丢掉的 IDR 永远等不回来 —— 这正是「马赛克残留会一直持续」而不是
         * 「闪一帧就过」的原因。现在关键帧只由 au_has_idr（NAL type 5）决定。 */
        if (marker) au_on_slice_done(s, 1);
        return added;
    }

    if (nal_type == 28) { /* FU-A */
        unsigned char fu_ind, fu_hdr;
        int start, end, typ;
        int added = 0;
        int late_rtx_cont = 0;
        if (n < 3) return 0;
        fu_ind = p[0];
        fu_hdr = p[1];
        start = (fu_hdr & 0x80) != 0;
        end = (fu_hdr & 0x40) != 0;
        typ = fu_hdr & 0x1F;

        if (start) {
            unsigned char nh = (unsigned char)((fu_ind & 0xE0) | typ);
            static const unsigned char sc[4] = {0, 0, 0, 1};
            if (g_rtp.pkt_is_rtx) {
                /* 保护晚到重传的 FU-A start：正在拼另一片时不能截断当前 FU-A，
                 * 否则仅保留当前 AU 继续把重传片拼入（不能 flush/reset）。 */
                if (g_rtp.in_fu) return 0;
            } else if (g_rtp.in_fu) {
                /* 上一 AU 没等到 end 就来了新 start：整帧作废。
                 * 旧代码只是 cm_buf_reset 了事，既不计账也不补 PLI，
                 * 于是丢帧完全隐形。 */
                s->stats.vid_au_drop++;
                g_rtp.drop_streak++;
                kf_request(s, "truncated AU");
                rtp_reset_au();
            } else if (g_rtp.au_broken) {
                /* 遇 au_broken 且已有数据时应走 flush_frame（计账/丢弃或已补齐推帧），
                 * 只有空缓冲区（孤儿标记）才静默 rtp_reset_au()。 */
                if (g_rtp.have_data) flush_frame(s);
                else rtp_reset_au();
            }
            if (typ == 1 || typ == 5) {
                unsigned char hdr[2 + 32];
                int hn = 0, k;
                hdr[hn++] = nh;
                for (k = 2; k < n && hn < (int)sizeof(hdr); k++) hdr[hn++] = p[k];
                {
                    int fm = 0, st = 0, fnum = -1;
                    int ok = (slice_parse(hdr, hn, &fm, &st, g_rtp.log2_fn, &fnum) == 0);
                    if (note_slice_pkt(ok, fm)) {
                        /* 新图像的第一个 slice：先把上一帧交出去，再让这个
                         * 切片从干净状态开始。 */
                        au_flush_boundary(s);
                        if (g_rtp.au_hold_state == 1) {
                            if (typ == 5) {
                                g_rtp.au_hold_state = 2;
                                g_rtp.au_hold_until_ms = 0;
                                rtp_reset_au();
                            } else {
                                g_rtp.au_hold_drop++;
                                return 0;
                            }
                        }
                        note_slice(ok, fm);
                    }
                    if (ok && fm == 0 && fnum >= 0) g_rtp.au_frame_num = fnum;
                }
            }
            if (!g_rtp.au_start_ms) g_rtp.au_start_ms = cm_now_ms();
            {
                uint32_t off = (uint32_t)g_rtp.frame.len;
                if (cm_buf_put(&g_rtp.frame, sc, 4) == 0 &&
                    cm_buf_put(&g_rtp.frame, &nh, 1) == 0) {
                    g_rtp.in_fu = 1;
                    g_rtp.have_data = 1;
                    g_rtp.au_has_slice = 1;   /* FU-A 承载的一定是切片 */
                    if (typ == 5) {
                        g_rtp.au_has_idr = 1;
                        gap_upgrade_since(g_rtp.au_start_ms);
                    }
                    au_seg_add(seq, off, 0); /* len 稍后补：本包正文还没 append */
                }
            }
            /* 关键帧计数只在 flush_frame 里做，避免 start + flush 双计 */
        }
        if (!g_rtp.in_fu) {
            if (!start && g_rtp.pkt_is_rtx && g_rtp.have_data) {
                /* Bug A 保护：FU-A 中间片晚于 end=1 到达但属于当前 AU 的重传片，
                 * 允许直接按 seq 记段拼入 frame，flush 时会按 seq 重排恢复。 */
                late_rtx_cont = 1;
            } else {
                /* 丢了 start：后续非重传分片无法归属，全部丢弃。
                 * 因为本片已经被丢弃，必须清 au_broken_fixable=0 防止后续误判已修好。 */
                if (!g_rtp.au_broken) {
                    g_rtp.au_broken = 1;
                    s->stats.vid_au_drop++;
                    gap_add(seq, NACK_PRIO_P);
                    au_mark_missing(seq);
                    kf_request(s, "FU-A start lost");
                }
                g_rtp.au_broken_fixable = 0;
                return 0;
            }
        }
        if (n > 2) {
            uint32_t off = (uint32_t)g_rtp.frame.len;
            if (cm_buf_put(&g_rtp.frame, p + 2, (size_t)(n - 2)) == 0) {
                int last = g_rtp.seg_n - 1;
                /* start 那个槽位只是占位（len=0），这里把真正的长度补上；
                 * 后续分片各占一个槽位，并记下自己在 frame 里的偏移。 */
                if (last >= 0 && g_rtp.segs[last].seq == seq && g_rtp.segs[last].len == 0) {
                    g_rtp.segs[last].len = 5u + (uint32_t)(n - 2);
                } else {
                    au_seg_add(seq, off, (uint32_t)(n - 2));
                }
                added = 1;
            }
        }
        if (end && !late_rtx_cont) {
            g_rtp.in_fu = 0;
            /* ★ 多 slice 修复：FU-A 承载的也可能是多 slice 帧里的一个 slice，
             * marker 同样不必等于帧边界。交给 au_on_slice_done 统一判。 */
            au_on_slice_done(s, marker);
        }
        return added;
    }

    if (nal_type == 25 || nal_type == 26 || nal_type == 27) {
        /* STAP-B / MTAP / FU-B 在 packetization-mode=1 的网关里不会出现 */
        return 0;
    }

    if (nal_type == 7) {
        int w = 0, h = 0, prof = 0, lev = 0, l2 = 0;
        if (sps_parse_size(p, n, &w, &h, &prof, &lev, &l2) == 0) {
            note_sps(s, w, h, prof, lev, l2);
        }
    }
    if (nal_type == 7 || nal_type == 8) cache_param_set(p, n);
    /* ★ 多 slice 修复：新图像的第一个 slice 到了 → 先把上一帧放出去。
     * 这一步必须在 annexb_put 之前做，否则新 slice 的字节会被拼进上一帧。 */
    if (nal_type == 1 || nal_type == 5) {
        int fm = 0, st = 0, fnum = -1;
        int ok = (slice_parse(p, n, &fm, &st, g_rtp.log2_fn, &fnum) == 0);
        if (note_slice_pkt(ok, fm)) {
            au_flush_boundary(s);
            if (g_rtp.au_hold_state == 1) {
                if (nal_type == 5) {
                    g_rtp.au_hold_state = 2;
                    g_rtp.au_hold_until_ms = 0;
                    rtp_reset_au();
                } else {
                    g_rtp.au_hold_drop++;
                    return 0;
                }
            }
            note_slice(ok, fm);   /* 复位后重新登记这个 slice */
        }
        if (ok && fm == 0 && fnum >= 0) g_rtp.au_frame_num = fnum;
        g_rtp.au_has_slice = 1;
    }
    if (nal_type == 5) g_rtp.au_has_idr = 1;

    /* 单 NAL（含 SPS=7 / PPS=8 / 普通切片 1、5） */
    {
        int added = 0;
        uint32_t off = (uint32_t)g_rtp.frame.len;
        if (annexb_put(&g_rtp.frame, p, n) == 0) {
            au_seg_add(seq, off, 4u + (uint32_t)n);
            if (nal_type == 7) g_rtp.au_has_sps = 1;
            else if (nal_type == 8) g_rtp.au_has_pps = 1;
            added = 1;
            g_rtp.have_data = 1;
        }
        if (nal_type == 5 || nal_type == 7 || nal_type == 8) {
            if (!g_rtp.au_start_ms) g_rtp.au_start_ms = cm_now_ms();
            gap_upgrade_since(g_rtp.au_start_ms);
        }
        /* marker 未必等于帧边界（网关按切片组打 marker），交给 au_on_slice_done 判。 */
        if (marker) au_on_slice_done(s, 1);
        return added;
    }
}

/* ---------------- 对外入口 ---------------- */

/* SRTP 解密失败（认证失败/重放）时由 cm_media.c 调用。
 *
 * ★ 这是 bug 3 的第二条上游通路，旧代码完全没有覆盖：
 *   cm_media.c 对 plen==-7 只打了 CM_LOGD("#%d srtp auth fail") 就 over
 *   （cm_media.c:142-143）——丢一个包就完事。若丢的是 FU-A 的中间片，
 *   剩下的片照样拼进同一个 AU 并被推给解码器（正是「上一帧马赛克残留」）。
 *   而且 SRTP 层看不出这是视频包，只有 RTP 层知道「当前 AU 已经不完整」。
 *
 * 所以这里做两件事：把当前 AU 标脏（flush 时整帧丢弃）+ 补一次 PLI。
 * 注意 pkt 的 RTP 头是明文（SRTP 只加密 payload），调用方可以据此判断 PT。 */
void cm_rtp_note_stale(cm_sess *s, const char *why) {
    if (!s) return;
    pthread_mutex_lock(&g_rtp_mu);
    if (g_rtp.have_data || g_rtp.in_fu) {
        if (!g_rtp.au_broken) {
            g_rtp.au_broken = 1;
            s->stats.vid_au_drop++;
        }
    }
    pthread_mutex_unlock(&g_rtp_mu);
    /* 关键帧请求放在锁外：cm_send_pli 会做 UDP send，不该持锁 */
    kf_request(s, why ? why : "srtp auth fail");
}

/* 视频管线被重建后调用（见 cm_media.c 的上屏看门狗）。
 *
 * 新解码器没有任何参考帧，所以必须：
 *   1. 丢掉正在拼的半截 AU（它属于旧解码器的时间线，拼完推过去只会花屏）；
 *   2. 清缺口表 —— 那些序号对应的是旧管线的数据，补回来也没人用；
 *   3. 关掉关键帧闸门（have_kf=0）并清掉饥饿/放行计时，让后续 P 帧被挡在
 *      外面，直到真的收到一个新 IDR；
 *   4. 立刻补一次 PLI，别等 cm_kf_tick 的 2 秒节拍。
 * **不清 SPS/PPS 缓存**：终末地的 IDR 不带参数集（每局 3~4 次
 * `IDR without SPSPPS, injected cached parameter sets`），新解码器要靠
 * 缓存里的 SPS/PPS 才能初始化，清了反而开不出画面。 */
void cm_rtp_after_rebuild(cm_sess *s) {
    if (!s) return;
    pthread_mutex_lock(&g_rtp_mu);
    if (!g_rtp_init) {
        cm_buf_init(&g_rtp.frame);
        cm_buf_init(&g_rtp.sps);
        cm_buf_init(&g_rtp.pps);
        cm_buf_init(&g_rtp.au_out);
        g_rtp_init = 1;
    }
    g_rtp.sess_id = s->id;
    rtp_reset_au();
    jb_reset();
    g_rtp.gap_n = 0;
    g_rtp.seg_n = 0;
    g_rtp.drop_streak = 0;
    g_rtp.have_seq = 0;
    g_rtp.last_seq = 0;
    s->have_kf = 0;
    s->kf_starve_ms = 0;
    s->relax_until_ms = 0;
    /* ★ READY 重置换掉了整个解码器实例：新实例的 DPB 是空的，h264parse 也
     * 重新开始协商 caps —— 所以「下游已有参数集」这个事实作废，要重新补。
     * 不清的话，重置后第一条 P 帧仍然不带 SPS/PPS，新实例又卡在等参数集。 */
    s->params_pushed = 0;
    pthread_mutex_unlock(&g_rtp_mu);
    kf_request(s, "pipeline rebuild");
}


/* 被放弃重传（TTL 过期 / 轮数用完）的缺口累计数。
 * 判据：它增长、但 `AU repaired by retransmissions` 不再跟着涨，就说明
 * 缺片帧现在被整帧丢弃（而不是被当成「补好了」推给解码器）——
 * 这正是 2026-11-18「校园网马赛克残留」的修复点。 */
uint64_t cm_rtp_gap_forgot(void) {
    uint64_t v;
    pthread_mutex_lock(&g_rtp_mu);
    v = g_rtp.vid_gap_forgot;
    pthread_mutex_unlock(&g_rtp_mu);
    return v;
}
void cm_rtp_reset(cm_sess *s) {
    if (!s) return;
    pthread_mutex_lock(&g_rtp_mu);
    if (!g_rtp_init) {
        cm_buf_init(&g_rtp.frame);
        cm_buf_init(&g_rtp.sps);
        cm_buf_init(&g_rtp.pps);
        cm_buf_init(&g_rtp.au_out);
        g_rtp_init = 1;
    }
    rtp_reset_all();
    g_rtp.sess_id = s->id;
    /* P1-7：换局时饥饿/放行计时必须归零。否则上一局留下的
     * relax_until_ms 会在新局开头就把闸门当成「已放行」状态处理。 */
    s->kf_starve_ms = 0;
    s->relax_until_ms = 0;
    pthread_mutex_unlock(&g_rtp_mu);
}

/* ---- RTCP RR 的统计埋点（bug1）----
 *
 * 只在"确认是本路视频"之后累加三个量：received、扩展最高序号、抖动。
 * 刻意**不碰**任何判定逻辑：调用点之后的 vid_dup / vid_lost / vid_reorder
 * 与关键帧闸门一行都没改，本函数只是旁路观测。
 *
 * 为什么 received 含重复包/乱序包：RFC 3550 A.3 的口径是"网关发出来的包
 * 我们收到几个"，expected - received 才是网络丢包。若只数"干净前进的包"，
 * 重复包会被算成丢包，网关就会看到一个虚高的丢包率。
 */
/* 音视频两路流共用的统计内核：扩展最高序号 + 到达间隔抖动。
 *
 * 为什么做成"传一堆指针"的形态：视频和音频的状态分别放在 cm_stats 的两个
 * 字段组里（vid_* / aud_*），而算法一模一样，只有 RTP 时钟不同（视频 90000，
 * Opus 48000）。用指针传状态，比复制两份 20 行逻辑更不容易写歪一边。
 * 它只写统计字段，不读也不改任何判定状态（vid_dup / vid_lost / 闸门）。 */
static void rr_note_seq_jitter(uint16_t seq, uint32_t ts, uint32_t clock_hz,
                               uint32_t *ext_max, uint32_t *ext_base, int *have_ext,
                               uint64_t *jitter_q4, int32_t *last_transit, int *have_jit,
                               uint32_t *prior_exp, uint64_t *prior_rcv) {
    uint64_t now = cm_now_ms();
    /* 到达时刻换算到该路的 RTP 时钟（1ms = clock_hz/1000 单位）。乘完之后取
     * 32 位截断无所谓：后续全是模 2^32 的差值运算，和 RTP 时间戳本身一样回绕。 */
    uint32_t arrive = (uint32_t)(now * (uint64_t)clock_hz / 1000ULL);

    /* ---- 扩展最高序号（RFC 3550 A.1 的简化版）----
     * 用 int16 的符号差判前进/迟到：正数=前进（含跨 65536 回绕），
     * 非正=迟到或乱序，不推进最高序号。极大正向跳跃（> MAX_DROPOUT）
     * 按 RFC 也视为乱序而不是前进。 */
    if (!*have_ext) {
        *have_ext = 1;
        *ext_base = seq;
        *ext_max = seq;
        /* RR 的 fraction lost 需要和 ext_max 同基准的"上一次快照"。
         * 这里把基准放在包流起点前一个序号，语义上等价于"从第一个包开始
         * 统计"，否则第一次 RR 会拿 ext_max 去减 0，得到一个
         * 「丢了 99%」的假值（初始 seq 本身就有几十万）。 */
        *prior_exp = seq - 1u;
        *prior_rcv = 0;
    } else {
        int16_t d = (int16_t)(seq - (uint16_t)(*ext_max & 0xFFFFu));
        if (d > 0 && (uint32_t)d <= RR_MAX_DROPOUT) {
            *ext_max += (uint32_t)d;
        }
    }

    /* ---- 到达间隔抖动（RFC 3550 A.8）----
     * D = (到达时刻 - 时间戳) 与上一包的差；J += (|D| - J) / 16。
     * 内部按 Q4 定点保存，避免整数除法把很小的抖动直接抹成 0。 */
    if (*have_jit) {
        int32_t transit = (int32_t)(arrive - ts);
        int32_t d = transit - *last_transit;
        uint32_t ad = (d < 0) ? (uint32_t)(-d) : (uint32_t)d;
        int64_t q = (int64_t)*jitter_q4;
        q += (((int64_t)ad << 4) - q) / 16;
        if (q < 0) q = 0;
        *jitter_q4 = (uint64_t)q;
        *last_transit = transit;
    } else {
        *have_jit = 1;
        *last_transit = (int32_t)(arrive - ts);
        *jitter_q4 = 0;
    }
}

/* 视频侧入口：received 计数 + 上面那个内核。 */
static void rr_note_video(cm_sess *s, uint16_t seq, uint32_t ts) {
    s->stats.vid_rx++;
    rr_note_seq_jitter(seq, ts, VIDEO_CLOCK_HZ,
                       &s->stats.ext_seq_max, &s->stats.ext_seq_base,
                       &s->stats.have_ext_seq, &s->stats.jitter_q4,
                       &s->stats.last_transit, &s->stats.have_jitter,
                       &s->stats.rr_expected_prior, &s->stats.rr_received_prior);
}

/* 音频侧入口（Opus 走 48000Hz 时钟，不能套用视频的 90000）。
 *
 * 调用点在 SSRC 校验之后、推送 appsrc 之前：口径是「网关发过来的、属于这路
 * 音频的包收到了几个」，与"成功推进 GStreamer"无关 —— 和视频侧 received 含
 * 重复/乱序包是同一个道理（RFC 3550 A.3）。 */
static void rr_note_audio(cm_sess *s, uint16_t seq, uint32_t ts) {
    s->stats.aud_rx++;
    rr_note_seq_jitter(seq, ts, (uint32_t)AUDIO_CLOCK_HZ,
                       &s->stats.aud_ext_seq_max, &s->stats.aud_ext_seq_base,
                       &s->stats.have_aud_ext_seq, &s->stats.aud_jitter_q4,
                       &s->stats.aud_last_transit, &s->stats.have_aud_jitter,
                       &s->stats.aud_rr_expected_prior, &s->stats.aud_rr_received_prior);
}

/* ---------------- 视频 RTP 乱序重排缓冲 + 下游投递 ---------------- */

static void jb_reset(void) {
    int i;
    for (i = 0; i < JB_CAP; i++) g_rtp.jb[i].used = 0;
    g_rtp.jb_count = 0;
    g_rtp.jb_have_next = 0;
    g_rtp.jb_next_seq = 0;
    g_rtp.jb_stall_since_ms = 0;
    g_rtp.jb_nack_queued = 0;
    g_rtp.jb_reordered = 0;
}

static void jb_refresh_stall(void) {
    int i;
    uint64_t min_arr = 0;
    if (g_rtp.jb_count <= 0) {
        g_rtp.jb_count = 0;
        g_rtp.jb_stall_since_ms = 0;
        g_rtp.jb_nack_queued = 0;
        return;
    }
    for (i = 0; i < JB_CAP; i++) {
        if (!g_rtp.jb[i].used) continue;
        if (!min_arr || g_rtp.jb[i].arr_ms < min_arr) min_arr = g_rtp.jb[i].arr_ms;
    }
    g_rtp.jb_stall_since_ms = min_arr;
    g_rtp.jb_nack_queued = 0;
}

/* 连续投递从 jb_next_seq 开始已到齐的缓冲包。count_reordered=1 表示这次排空由
 * 缺失包按时到达触发（无损救回乱序包），计入 vid_jb_reordered。 */
static void jb_drain(cm_sess *s, int count_reordered) {
    while (g_rtp.jb_count > 0) {
        int i, found = -1;
        for (i = 0; i < JB_CAP; i++) {
            if (g_rtp.jb[i].used && g_rtp.jb[i].seq == g_rtp.jb_next_seq) {
                found = i;
                break;
            }
        }
        if (found < 0) break;
        g_rtp.jb[found].used = 0;
        g_rtp.jb_count--;
        g_rtp.jb_next_seq = (uint16_t)(g_rtp.jb_next_seq + 1);
        if (count_reordered) {
            g_rtp.jb_reordered++;
            s->stats.vid_jb_reordered++;
        }
        rtp_deliver_video(s, g_rtp.jb[found].data, g_rtp.jb[found].len,
                          g_rtp.jb[found].marker, g_rtp.jb[found].seq,
                          g_rtp.jb[found].ts);
    }
    jb_refresh_stall();
}

static int jb_find_min_seq(uint16_t *out_seq, int16_t *out_d, uint64_t *out_arr) {
    int i, have = 0;
    int16_t min_d = 0;
    uint16_t min_seq = 0;
    uint64_t min_arr = 0;
    for (i = 0; i < JB_CAP; i++) {
        int16_t d;
        if (!g_rtp.jb[i].used) continue;
        d = (int16_t)(g_rtp.jb[i].seq - g_rtp.jb_next_seq);
        if (!have || d < min_d) {
            have = 1;
            min_d = d;
            min_seq = g_rtp.jb[i].seq;
        }
        if (!min_arr || g_rtp.jb[i].arr_ms < min_arr) min_arr = g_rtp.jb[i].arr_ms;
    }
    if (!have) return 0;
    if (out_seq) *out_seq = min_seq;
    if (out_d) *out_d = min_d;
    if (out_arr) *out_arr = min_arr;
    return 1;
}

/* 清空缓冲中所有包（按 seq 升序投递），用于大跳跃或槽满保护。 */
static void jb_flush_all(cm_sess *s) {
    while (g_rtp.jb_count > 0) {
        uint16_t min_seq = 0;
        if (!jb_find_min_seq(&min_seq, NULL, NULL)) {
            g_rtp.jb_count = 0;
            break;
        }
        g_rtp.jb_next_seq = min_seq;
        jb_drain(s, 0);
    }
    g_rtp.jb_stall_since_ms = 0;
    g_rtp.jb_nack_queued = 0;
}

static void jb_check_timeout(cm_sess *s, uint64_t now) {
    if (!s || !g_rtp.jb_have_next) return;
    while (g_rtp.jb_count > 0) {
        uint16_t min_seq = 0;
        int16_t min_d = 0;
        uint64_t min_arr = 0;
        if (!jb_find_min_seq(&min_seq, &min_d, &min_arr)) {
            g_rtp.jb_count = 0;
            g_rtp.jb_stall_since_ms = 0;
            g_rtp.jb_nack_queued = 0;
            break;
        }
        if (min_d <= 0) {
            g_rtp.jb_next_seq = min_seq;
            jb_drain(s, 0);
            continue;
        }
        if (!g_rtp.jb_stall_since_ms) g_rtp.jb_stall_since_ms = min_arr;
        if ((int64_t)(now - g_rtp.jb_stall_since_ms) >= (int64_t)JB_WAIT_MS) {
            /* 等待超过 JB_WAIT_MS(45ms)：判为真丢包，跳到 min_seq 按序投递，
             * 由 rtp_deliver_video 正式登记缺口、标残 AU 并补 PLI/NACK。 */
            g_rtp.jb_next_seq = min_seq;
            jb_drain(s, 0);
            continue;
        }
        if (!g_rtp.jb_nack_queued &&
            (int64_t)(now - g_rtp.jb_stall_since_ms) >= (int64_t)JB_NACK_MS) {
            /* 等待超过 JB_NACK_MS(15ms)：提前登记 NACK，但不标 au_broken/vid_lost */
            int k;
            unsigned char prio = (g_rtp.au_has_idr ? NACK_PRIO_IDR : NACK_PRIO_P);
            for (k = 0; k < (int)min_d && k < 64; k++) {
                gap_add((uint16_t)(g_rtp.jb_next_seq + (uint16_t)k), prio);
            }
            g_rtp.jb_nack_queued = 1;
        }
        break;
    }
}

/* 将已按序（或重传/超时放行）的视频 RTP 包送入 H.264 拆包器。调用方须持有 g_rtp_mu。 */
static void rtp_deliver_video(cm_sess *s, const unsigned char *payload, int plen,
                              int marker, uint16_t seq, uint32_t ts) {
    int in_gap_table = 0, in_miss_list = 0;
    g_rtp.pkt_is_rtx = 0;

    if (!g_rtp.have_seq) {
        g_rtp.have_seq = 1;
        g_rtp.last_seq = seq;
    } else {
        uint16_t diff = (uint16_t)(seq - g_rtp.last_seq);
        if (diff == 0) {
            /* 重复包：直接丢，绝不能 append（会把分片内容拼两遍） */
            s->stats.vid_dup++;
            return;
        }
        if (diff == 1) {
            g_rtp.last_seq = seq;
        } else if (diff < 0x8000u) {
            /* 正向缺口 diff-1 个包丢了。 */
            uint16_t prev = g_rtp.last_seq;
            int k;
            unsigned char prio = (g_rtp.au_has_idr ? NACK_PRIO_IDR : NACK_PRIO_P);
            s->stats.vid_lost += (uint64_t)(diff - 1);
            g_rtp.last_seq = seq;
            for (k = 1; k < (int)diff && k <= 64; k++) {
                uint16_t miss = (uint16_t)(prev + k);
                gap_add(miss, prio);
                au_mark_missing(miss);
            }
            if ((int)diff > 64) {
                g_rtp.au_broken = 1;
                g_rtp.au_broken_fixable = 0;
            }
            if (!g_rtp.au_broken) {
                g_rtp.au_broken = 1;
                g_rtp.au_broken_fixable = 1;
                if (s->stats.vid_lost <= LOSS_LOG_MAX) {
                    CM_LOGW("#%d rtp gap: lost %d pkt(s) (seq %u->%u), NACK queued",
                            s->id, (int)(diff - 1), (unsigned)prev, (unsigned)seq);
                } else if (s->stats.vid_lost % 100 == 0) {
                    CM_LOGW("#%d rtp gap total lost=%llu au_drop=%llu nack=%llu",
                            s->id, (unsigned long long)s->stats.vid_lost,
                            (unsigned long long)s->stats.vid_au_drop,
                            (unsigned long long)s->stats.vid_nack_req);
                }
                kf_request(s, "rtp gap");
            }
        } else {
            /* 落后超过半个序号空间 = 旧包（重传或超时后迟到）。 */
            if (gap_contains(seq)) in_gap_table = 1;
            else if (au_miss_contains(seq)) in_miss_list = 1;
            if (in_gap_table || in_miss_list) {
                int for_cur_au = au_miss_contains(seq);
                if (!for_cur_au) {
                    if (!g_rtp.au_have_range ||
                        (int16_t)(seq - g_rtp.au_first_seq) < 0 ||
                        (int16_t)(seq - g_rtp.au_last_seq) > 0) {
                        s->stats.vid_stale_rtx++;
                        if (s->stats.vid_stale_rtx <= LOSS_LOG_MAX) {
                            CM_LOGD("#%d stale retransmit seq=%u outside AU [%u,%u], dropped",
                                    s->id, (unsigned)seq,
                                    (unsigned)g_rtp.au_first_seq,
                                    (unsigned)g_rtp.au_last_seq);
                        }
                        return;
                    }
                }
                g_rtp.pkt_is_rtx = 1;   /* hold 期间唯一允许入帧的来源 */
            } else {
                s->stats.vid_reorder++;
                g_rtp.au_broken = 1;
                if (s->stats.vid_reorder <= LOSS_LOG_MAX) {
                    CM_LOGW("#%d rtp reorder: seq %u behind last %u, drop AU",
                            s->id, (unsigned)seq, (unsigned)g_rtp.last_seq);
                }
                return;
            }
        }
    }

    g_rtp.last_ts = ts;
    if (g_rtp.frame.len > FRAME_CAP) {
        s->stats.vid_au_drop++;
        g_rtp.drop_streak++;
        if (!g_rtp.au_broken) {
            g_rtp.au_broken = 1;
            kf_request(s, "AU over frame cap");
        }
        rtp_reset_au();
    }

    {
        int appended = handle_h264(s, payload, plen, marker, seq);
        if (g_rtp.pkt_is_rtx && appended) {
            /* 只有实际把 payload 拼进 AU 之后才摘除缺口，避免 Bug A 假修复 */
            if (in_gap_table) gap_satisfied(seq);
            else au_miss_take(seq);
            s->stats.vid_nack_recovered++;
            if (in_miss_list) {
                s->stats.vid_gap_late++;
                if (s->stats.vid_gap_late <= LOSS_LOG_MAX ||
                    (s->stats.vid_gap_late % 50u) == 0) {
                    CM_LOGI("#%d late retransmit seq=%u accepted (%llu/%llu, missing left=%d)",
                            s->id, (unsigned)seq,
                            (unsigned long long)s->stats.vid_gap_late,
                            (unsigned long long)s->stats.vid_nack_recovered,
                            g_rtp.au_missing);
                }
            }
            if (s->stats.vid_nack_recovered <= LOSS_LOG_MAX ||
                (s->stats.vid_nack_recovered % 100u) == 0) {
                CM_LOGI("#%d retransmit recovered seq=%u (%llu/%llu)",
                        s->id, (unsigned)seq,
                        (unsigned long long)s->stats.vid_nack_recovered,
                        (unsigned long long)s->stats.vid_nack_req);
            }
            if (g_rtp.au_hold_state == 1 && g_rtp.au_broken &&
                g_rtp.au_broken_fixable && g_rtp.au_missing == 0) {
                g_rtp.au_hold_state = 2;
                g_rtp.au_hold_until_ms = 0;
                flush_frame(s);
            } else if (g_rtp.au_slice_unknown && marker) {
                flush_frame(s);
            }
        }
    }
    g_rtp.pkt_is_rtx = 0;
}

void cm_rtp_on_packet(cm_sess *s, unsigned char *pkt, int len, const char *from_ip,
                      int from_port) {
    int hlen, pt, marker;
    const unsigned char *payload;
    int plen;
    uint32_t ssrc;
    (void)from_ip;
    (void)from_port;

    if (!s || len < 12) return;
    if ((pkt[0] & 0xC0) != 0x80) return;

    hlen = 12 + (pkt[0] & 0x0f) * 4;
    if ((pkt[0] & 0x10) && len >= hlen + 4) {
        int ext_words = (pkt[hlen + 2] << 8) | pkt[hlen + 3];
        hlen += 4 + ext_words * 4;
    }
    if (hlen >= len) return;

    marker = (pkt[1] & 0x80) != 0;
    pt = pkt[1] & 0x7F;
    ssrc = cm_rd32(pkt + 8);
    payload = pkt + hlen;
    plen = len - hlen;

    s->stats.rtp_rx++;
    s->stats.bytes_rx += (uint64_t)len;
    if (pt < 128) s->stats.pt_hist[pt]++;

    if (pt == s->cfg.video_pt) {
        uint16_t seq;
        uint32_t ts;
        uint64_t now;
        if (s->cfg.video_ssrc && ssrc != s->cfg.video_ssrc) return;
        s->stats.vid_ssrc_seen = ssrc;
        pthread_mutex_lock(&g_rtp_mu);
        g_rtp.pkt_is_rtx = 0;
        if (!g_rtp_init) {
            cm_buf_init(&g_rtp.frame);
            cm_buf_init(&g_rtp.sps);
            cm_buf_init(&g_rtp.pps);
            cm_buf_init(&g_rtp.au_out);
            g_rtp_init = 1;
        }
        if (g_rtp.sess_id != s->id) {
            g_rtp.sess_id = s->id;
            rtp_reset_all();
            CM_LOGI("#%d video rtp ctx reset for session", s->id);
        }

        seq = (uint16_t)((pkt[2] << 8) | pkt[3]);
        ts = cm_rd32(pkt + 4);
        rr_note_video(s, seq, ts);
        now = cm_now_ms();

        if (!g_rtp.jb_have_next) {
            g_rtp.jb_have_next = 1;
            g_rtp.jb_next_seq = (uint16_t)(seq + 1);
            g_rtp.jb_stall_since_ms = 0;
            g_rtp.jb_nack_queued = 0;
            rtp_deliver_video(s, payload, plen, marker, seq, ts);
        } else {
            int16_t d = (int16_t)(seq - g_rtp.jb_next_seq);
            if (d == 0) {
                /* 按序到达：零拷贝直通，同时摘除可能因 >15ms 提前登记的 NACK */
                if (g_rtp.gap_n > 0) gap_satisfied(seq);
                g_rtp.jb_next_seq = (uint16_t)(seq + 1);
                g_rtp.jb_stall_since_ms = 0;
                g_rtp.jb_nack_queued = 0;
                rtp_deliver_video(s, payload, plen, marker, seq, ts);
                jb_drain(s, 1);
                jb_check_timeout(s, now);
            } else if (d > 0 && d < JB_CAP) {
                int i, free_idx = -1, dup = 0;
                for (i = 0; i < JB_CAP; i++) {
                    if (g_rtp.jb[i].used) {
                        if (g_rtp.jb[i].seq == seq) { dup = 1; break; }
                    } else if (free_idx < 0) {
                        free_idx = i;
                    }
                }
                if (dup) {
                    s->stats.vid_dup++;
                    pthread_mutex_unlock(&g_rtp_mu);
                    return;
                }
                if (plen > JB_PKT_MAX) {
                    jb_flush_all(s);
                    g_rtp.jb_next_seq = (uint16_t)(seq + 1);
                    rtp_deliver_video(s, payload, plen, marker, seq, ts);
                    pthread_mutex_unlock(&g_rtp_mu);
                    return;
                }
                if (free_idx < 0) {
                    /* 缓冲满时强制推进最早的一段以腾出槽位 */
                    uint16_t min_seq = 0;
                    if (jb_find_min_seq(&min_seq, NULL, NULL)) {
                        g_rtp.jb_next_seq = min_seq;
                        jb_drain(s, 0);
                    }
                    for (i = 0; i < JB_CAP; i++) {
                        if (!g_rtp.jb[i].used) { free_idx = i; break; }
                    }
                }
                if (free_idx >= 0) {
                    g_rtp.jb[free_idx].used = 1;
                    g_rtp.jb[free_idx].seq = seq;
                    g_rtp.jb[free_idx].ts = ts;
                    g_rtp.jb[free_idx].marker = marker;
                    g_rtp.jb[free_idx].len = plen;
                    g_rtp.jb[free_idx].arr_ms = now;
                    if (plen > 0) memcpy(g_rtp.jb[free_idx].data, payload, (size_t)plen);
                    g_rtp.jb_count++;
                    if (!g_rtp.jb_stall_since_ms) {
                        g_rtp.jb_stall_since_ms = now;
                        g_rtp.jb_nack_queued = 0;
                    }
                    jb_check_timeout(s, now);
                } else {
                    jb_flush_all(s);
                    g_rtp.jb_next_seq = (uint16_t)(seq + 1);
                    rtp_deliver_video(s, payload, plen, marker, seq, ts);
                }
            } else if (d >= JB_CAP) {
                /* 跳跃超过重排窗口：清空现有缓冲并直接按新基准推进 */
                jb_flush_all(s);
                g_rtp.jb_next_seq = (uint16_t)(seq + 1);
                rtp_deliver_video(s, payload, plen, marker, seq, ts);
            } else {
                /* d < 0：落后于 jb_next_seq（重复包或 >45ms 后的重传/迟到包） */
                rtp_deliver_video(s, payload, plen, marker, seq, ts);
            }
        }
        pthread_mutex_unlock(&g_rtp_mu);
        return;
    }

    if (pt == s->cfg.audio_pt) {
        /* 取证：先不管 ssrc 是否匹配，前 3 个音频包都记一笔，
         * 这样能区分「网关没发音频」/「ssrc 对不上被丢」/「payload 不是 opus」。 */
        /* 只在前 3 个音频包上打一行摘要（TOC 首字节足以判断是不是裸 Opus）。 */
        if (s->stats.pt_hist[pt] <= 3) {
            CM_LOGI("#%d audio#%u pl=%d toc=%02x ssrc=%08x want=%08x",
                    s->id, s->stats.pt_hist[pt], plen, plen > 0 ? payload[0] : 0,
                    ssrc, s->cfg.audio_ssrc);
        }
        if (s->cfg.audio_ssrc && ssrc != s->cfg.audio_ssrc) return;
        /* RR 统计埋点（音频）：放在这之后 = 只统计"确实是这路音频的包"。
         * 与视频侧同理，它只写统计字段，音频推送与任何判定都不受影响。 */
        s->stats.aud_ssrc_seen = ssrc;
        rr_note_audio(s, (uint16_t)((pkt[2] << 8) | pkt[3]), cm_rd32(pkt + 4));
        if (s->abox && plen > 0) {
            if (cm_box_push(s->abox, payload, plen,
                            (uint64_t)cm_rd32(pkt + 4) * 1000000ULL / 48000, 0) == 0) {
                s->stats.audio_pkts++;
                s->stats.audio_bytes += (uint64_t)plen;
                if (!s->audio_ok) {
                    s->audio_ok = 1;
                    CM_LOGI("#%d first audio packet pushed", s->id);
                }
                emit_media_if_needed(s);
            }
        }
        return;
    }

    /* 认不出 PT：把前 4 个字节和 PT 打出来（按 PT 去重，避免刷屏），
     * 用于确认网关实际用的视频 PT 是不是 offer 里声明的那个。 */
    if (s->stats.rtp_bad <= 12) {
        CM_LOGW("#%d RTP unknown pt=%d (want video=%d audio=%d) ssrc=%08x len=%d hdr=%02x%02x%02x%02x",
                s->id, pt, s->cfg.video_pt, s->cfg.audio_pt, ssrc, len,
                pkt[0], pkt[1], pkt[2], pkt[3]);
    }
    s->stats.rtp_bad++;
}
