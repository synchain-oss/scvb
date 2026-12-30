# IPC_CONTRACT —— SCVB 共享内存契约(冻结契约)

> 状态: 冻结
> 最后更新: 2026-10-16(J186 修宪:§0 总则一句措辞订正「macOS 后续用 POSIX shm」→ 现行表述,布局零变化,依据 `docs/constitution/ipc-contract-v0.md` v1.7;此前 2026-08-25 J81 修宪转正:ctrl 广播区正式布局 + viz 段,依据 v1.6)
> 真源: 本文件(由 `docs/constitution/ipc-contract-v0.md` 蒸馏转正)

> ⛔ **本文件是冻结契约。** 修改前必读 `CONTRIBUTING.md` §8 与 `CLAUDE.md` §7。未经批准的改动 PR 会被直接关闭。

仲裁规则:`docs/constitution/` 只读副本是**修订源**(改动须走修宪流程);本文件是**实现/审查基准**(06 §3.4 review bot 比对对象)。两者分歧时,以已冻结实现代码与 `tests/golden/` 快照为准。

本文件是 IPC 冻结契约的仓内转正文档(06 §3.4 review bot prompt 明文要读的比对基准之一)。内容蒸馏自 `docs/constitution/ipc-contract-v0.md`(v1.6,含 J66 分组架构、J81 ctrl 广播区布局与 viz 段);段名/布局字段/对齐规则不得改。段名前缀 `SynchainSCVB.v1.` 与各 header 前两字段(magic/abi)永久冻结;布局改动必须 `abi+1` 且段名升 v2,新旧不互认。

## 0. 总则

- Windows 命名共享内存(CreateFileMapping,`Local\` 命名空间,同会话可见);macOS 用 POSIX shm(`shm_open`,段名的 `Local\` 前缀映射为 `/`)同布局(v1.7/J186 订正原句「后续用」:macOS 线已实现,布局 / abi 未改)
- 所有跨进程字段 `std::atomic`,static_assert lock-free + 布局(offsetof);缓存行 64B 对齐;ABI 版本字段先行
- 心跳双阈值(J10):各写入方每 ~250ms 更新自己的 heartbeat(steady clock ms);读取方 **>2000ms 视为陈旧**(UI 显示陈旧,按未连接处理);slot 接管/覆盖需 **≥5000ms 且 pid 存活探测失败**(双条件,保护 SPSC 前提)
- 无法枚举/删除残留段 → 固定段名 + 覆盖式重新初始化(带 generation 计数)

## 1. Registry 段:`Local\SynchainSCVB.v1.g{G}.registry`(4 KB;G=1..8,J66)

```c
// registry 段布局(4 KB;golden:InputSlot 起始 @64,OutputSlot 起始 @1024 = 64 + 15×64)
struct alignas(64) RegistryHeader {   // size 64(cacheline 0)
  atomic<u32> magic;                  // 0   = kScvbMagic('SCVB')
  atomic<u32> abi;                    // 4   = kScvbAbi(1)
  atomic<u32> generation;             // 8   覆盖式重初始化 +1
  u32 _pad;                           // 12
  u32 _reserved[12];                  // 16..64 填满 cacheline 0
};
struct alignas(64) InputSlot {        // size 64;×15(v1.4/J59),InputSlot0 @64
  atomic<u32> state;                  // 0   0=空闲 1=已声明 2=活跃
  u32 pid;                            // 4
  u32 sample_rate;                    // 8
  u32 max_block;                      // 12
  atomic<u64> heartbeat_ms;           // 16
  atomic<u64> capture_write_pos;      // 24  特征段已写到的时间线位置(样本)
  atomic<u32> flags;                  // 32  bit0 capturing / bit1 muted([J48],fetch_or/fetch_and)
  u32 _pad[7];                        // 36..64 填满 cacheline
};
struct alignas(64) OutputSlot {       // size 64;×1,OutputSlot0 @1024
  atomic<u32> state;                  // 0   0=空闲 1=已声明 2=活跃(主实例)
  u32 pid;                            // 4
  atomic<u64> heartbeat_ms;           // 8
  atomic<u32> connected_mask;         // 16  Output 视角:哪些 channel 数据健康(bit{N-1});离线下另含「Output 已接上这一轨」,见 §4 [J95①] 注
  atomic<u32> config_seq;             // 20  Output 配置版本号,Input UI 变化检测
  u32 _pad[10];                       // 24..64 填满 cacheline
};
```

- Input 实例 claim slot[channel_id-1]:CAS state 0→1;若已被占且心跳新鲜 → UI 报"channel 冲突";若心跳陈旧(≥5000ms 且 pid 存活探测失败,双阈值 J10)→ 覆盖
- 第二个 Output 实例:OutputSlot 已活跃 → 本实例进只读观察模式 + UI 警告(ADR-002;**同组内**语义,J66;不同组的 Output 各自独立为主实例)

## 2. 音频环段(每 channel 一个):`Local\SynchainSCVB.v1.g{G}.audio.ch{N}`(N=1..15,v1.4)

```c
struct AudioRingHeader {              // size 40 align 8
  atomic<u32> magic;                  // 0   = kScvbMagic
  atomic<u32> abi;                    // 4   = kScvbAbi
  u32 sample_rate;                    // 8
  u32 ring_frames;                    // 12  kDefaultRingFrames = 1<<19 = 524288 帧(≈10.9s @48k;mono/stereo 同帧数,字节数 ×channels)
  u32 channels;                       // 16  v1.4/J57:1=mono 2=stereo(claim 方在 prepareToPlay 写定;布局变化时原地改写,见下「几何纪律」)
  u32 _pad;                           // 20  对齐 8
  atomic<u64> write_head_samples;     // 24  时间线绝对样本位置:下一帧将写到的 timeline pos
  atomic<u64> epoch;                  // 32  时间线跳变(定位/循环回跳)、几何改写或离线一轮清环时 +1;停着之后从停住的位置后面起播时 +2(见下「实时起播」);读方据此丢弃跨代数据
};
float32 ring[ring_frames*channels]; // v1.4/J57:channels=1|2,stereo 为 interleaved LR(ADR-003 v2.0),地址 = ((timeline_pos & (ring_frames-1)) * channels + c)
```

- 写(Input 音频线程):按块以 playhead `timeInSamples` 为地址写入;transport 非线性跳变 → epoch+1 后继续(停着之后从停住的位置后面起播时 +2,见下「实时起播」)
- **几何纪律**([SL-505] 按已实现行为订正,见 SL-482 / SL-486):几何字段(`sample_rate` / `ring_frames` / `channels`)由 claim 方在 prepareToPlay 写定,**运行期可原地改写** —— 同一 channel 重新 prepare 时采样率或声道布局变了,或 attach 到一个几何与本次请求不符的存活旧段时,写方就地写新几何、`write_head_samples` 归零、`epoch`+1。段恒按 stereo 容量创建(`ring_frames`×2 个 float),改写不重开段、不扩容;mono 只用前半。读方的音频线程只用 attach 时发布的不可变几何快照寻址,**不按段头几何寻址**([A-5] 起音频线程每块按值比对段头 `channels`,只比对、不寻址,见下「读」);由读方非实时线程周期性按值比对段头几何,不一致即重绑、发布新快照(旧注释口径与订正理由见 `docs/contract-changes/20260926-j106-j107-sl505-contract-supplement.md`)
- **离线一轮的清环**([J95①] 措辞补充,布局 / abi 不变,见 `docs/contract-changes/20261102-offline-first-block-handoff.md`):Input 在 prepareToPlay 里看到宿主已宣告离线渲染时,`write_head_samples` 归零、`epoch`+1、环体清零,**几何字段不变**(写方此刻不在写,清环不在音频线程上)。这是几何改写之外写头归零的第二种情形,顺序同样是先归零、再 +1。读方看到写头为 0 时上一代一律不读;没赶上看到 0、直接看到新一代第一笔时走一般的换代规则,环里也已经没有上一轮的音频。所以这一轮带着离线标志 prepare 过、但没被宿主调用的 Input(被旁路、轨不参与)写头一直是 0,读方读不到它。从后面才开始写、但赶在 Output 第一块之前已经写过的 Input,读方把起点认在自己这一块,从这个起点到写方第一帧之间读到的是清环留下的零,而且算读到。这是下面 [A-5]「不早于写方本代真实的第一帧」和「每一帧都是写方写下的」在离线下的例外:离线下读方下锚不按实测提前量设限(退回一个环长那一档),锚可以早于写方第一帧。读方已经开始读之后才开始写的 Input 走一般的换代规则,一般读不到零,写头确认之前的块读失败。没带离线标志 prepare 的实例走不到这一步,只在 `ProcessData` 里报离线的宿主就是这样(prepare 时标志还没切):这时不清环,没被调用的 Input 留下的音频理论上可能读进文件开头
- **实时起播**(措辞补充,布局 / abi 不变,见 `docs/contract-changes/20261103-realtime-play-start.md`):走带停着时宿主照常调用 Input,Input 在停住的位置上反复重写同一段,不换代。
  - **写方**:按下播放后的第一块播放块在停住的位置上或它前面时,照旧 `epoch`+1;在它后面时 `epoch`+2。+2 时读方看到的和中间隔了一代一样:下面的起播窗口不放宽,上一代尾段也不读(它只在 epoch 只差 1 时可读)。读方的起播窗口从停住的位置起读,写方从后面起写时 [停住的位置, 起播点) 不是这一代写的,+2 让停着时重写的那一段、更早留在环里的旧内容都不会被当成这一代或上一代的数据读出来。从前面起写时这一段本来就是这一代写的,不加。Input 停着时重新 prepare,之后第一块就是播放块的,照同一条判(停在哪不随 prepare 清掉)。走带运行中的定位、循环回跳仍是 +1。
  - **读方的起播窗口**:Output 这次起播的第一块判定通过时,通过的这些轨打开起播窗口,直到 Output 的 [M] 看到走带在跑。判定要每一条在用的轨都满足,一条不满足就都不开:[M] 上一拍判它可达;Input 的 muted 位已置;[M] 停着时看到它的写头紧贴 Output 停住的位置(或者上一拍是这样、这一拍它已经从这里先走出去而 Output 还停着);第一块的时间线位置就是停住的位置。窗口里:
    - 写方在窗口打开之后换过代才读,之前环里的是停着时写的;
    - 这一代是从读方当前位置起写的(两方都从停住的位置起),首次下锚不受实测提前量的上界限制;这样下的锚,写头往前走多远都不撤,只有往回走才撤;
    - 读失败不计失准,也不计入 [A-6] 的宽限;读到了也不算这一代已经接上,窗口关了按刚接上算,给交接宽限;量到的提前量和步长不带进窗口之后的判定。
- 读(Output 音频线程):按自身块的 [t0,t1) 读取;区间未被覆盖(write_head 落后或 epoch 不符)→ 该轨该块静音 + 失准计数(UI 警告)。[A-5] 措辞补充(读方语义,布局 / abi / 写方行为不变,见 `docs/contract-changes/20261009-a5-reader-generation-handover.md`):
  - 「覆盖」按**代**判:读方只交出能确认「每一帧都是写方为该时间线位置写下的数据」的块(哪一代写的都可以),否则整块静音;
  - **当前一代**:从读方能确认的本代起点(不早于写方本代真实的第一帧)到 `write_head`;读方确认不了本代起点时(写方单独换代、读方自己没跳,例如写方领先时从停调恢复)只从已确认是本代的写头起读,之前的部分该块静音;
  - **上一代未被覆盖的尾段可读**:epoch 只差 1 时,上一代已确认写过、且新一代不可能写到同一环槽的那一段继续可读(例:写方领先时循环回绕或定位,读方还在播的上一圈 / 定位前尾段);`write_head` 归 0(几何改写、离线清环)时上一代一律不读;
    - [A-16] 措辞补充(读方语义,布局 / abi / 写方行为不变,见 `docs/contract-changes/20261014-a16-reader-precopy.md`):读方可以在写方发布写头之后、换代之前,把本代已确认的帧拷进读方进程内的私有缓冲。换代之后,只要新一代已发布的跨度整个在读方当前位置之下至少一个提前量、读方此后也没有跳变、漏读或静止重读,上一代尾段就从这份拷贝交出 —— 环槽是否已被新一代换掉、在途写落在哪里,都不再影响这些帧;交出的是读方拷贝时确认过的、写方为该位置写下的数据。新一代一旦发布到读方附近,这份拷贝立即作废;`write_head` 归 0、读方换绑时同样作废。「覆盖」按代判、几何改写时上一代一律不读、段头 `channels` 不一致不读、失准口径,一概不变;
  - 段头 `channels` 与读方几何快照不一致(布局正在改写、读方还没换绑)→ 该块不读(段头值只比对、不寻址);
  - 失准计数口径不变:只在本代已读到过数据之后、写方仍在推进却读不到或被套圈时计;换代交接期与写头停滞不计。[A-6] 补一条(见 `docs/contract-changes/20261011-a6-misalign-positive-presence.md`):本代还没读到过数据、写方在推进,读方却一直读不到(读方从一代开始就领先写头一类)时,同一段连续读失败超过宽限(读方时间线 200ms 与「2 × 实测提前量上界 + 一块」取大,按样本计;读方在已确认的本代起点之下那一形再加一个提前量上界)之后,写方在推进的每一块照计;写头停滞照旧不计;段头 `channels` 不一致而不读的块不计、也不算进宽限
- 单写单读 SPSC;时间线寻址天然容忍预测性引擎的提前写(ADR-002/D5)

## 3. 特征段(每 channel 一个):`Local\SynchainSCVB.v1.g{G}.feat.ch{N}`

```c
struct FeatHeader {                   // size 32 align 8
  atomic<u32> magic;                  // 0   = kScvbMagic
  atomic<u32> abi;                    // 4   = kScvbAbi
  u32 hop_ms;                         // 8   = kFeatHopMs(10)
  u32 capacity_hops;                  // 12  kFeatCapacityHops = 1<<17 = 131072(≈20 分钟)
  atomic<u64> base_hop;               // 16  环起始对应的时间线 hop 序号
  atomic<u64> write_hop;              // 24  已写到的 hop 序号(时间线寻址)
};
struct FeatFrame {                    // size 8 align 4
  f32 kw_ms;                          // 0   K-weighted mean-square
  f32 peak;                           // 4
};
FeatFrame ring[capacity_hops];
```

- 仅采集开关 ON 且播放时写;Output 在"分析"时按选区拉取快照并入 state(持久化归 Output,段只是运输)
- VAD 后验由 Output 离线从 kw_ms 计算(v1 能量域,ADR-008),特征段不存后验

## 4. 控制面:`Local\SynchainSCVB.v1.g{G}.ctrl`(16 KB;per-组各一份,J66)

- **ctrl 段布局落点(16 KB = kCtrlSegmentSize 16384)**:`CtrlHeader`@0(64B)→ 广播区@64(9344B)→ `OutputGlobalInfo`@9408(256B)→ 命令环 `CtrlRing`×15 @9664(每 channel 一条,各 448B = 64 头 + 16×24 记录);9664 + 15×448 = 16384 恰占满预算。

- **Output → Input 广播区**:当前 channels[15] 配置快照(v1.4)(label/priority/lead/pair;每轨 `auto_pan`/`auto_vol` 开关已删除,J65,由 freeze 自动化参数取代)+ `config_seq`;Input UI 轮询(25Hz Timer)显示,写操作通过命令环发回

- **广播区正式布局(v1.6/J81;落在 T06 冻结的预算内,不移动、不改写任何既有结构体)**

| 常量 | 值 | 变化 |
|---|---|---|
| `kCtrlBroadcastOffset` | 64 | 不变(T06 冻结) |
| `kCtrlBroadcastBytes` | 9344 | 不变(T06 冻结) |
| `sizeof(CtrlBroadcast)` | **2048** | 新增(落在 9344 预算内,余 7296 字节留给后续;其中 1920 字节已由 [J150] 轨道名区占用,见下) |

```c
struct CtrlChannelConfig {         // size 32 align 4;每轨配置镜像
  u32 priority;                    // 0    0..10
  u32 flags;                       // 4    bit0 enabled / bit1 lead_lock / bit2 lead_vol_exempt / bit3 participate_in_auto_pan
  u32 pair_id;                     // 8    0=无配对,1..7
  u32 freeze;                      // 12   bit0=pan 冻结,bit1=vol 冻结(J65 同一参数两位)
  u32 source_channels;             // 16   1|2(Input 实测值,Output 回镜像给全组)
  u32 _reserved[3];                // 20..32
};
struct CtrlBroadcast {             // size 2048 align 64;广播区总布局
  atomic<u32> seq;                 // 0    seqlock:写前 +1(奇)→ 写载荷 → 写后 +1(偶)
  atomic<u32> config_seq;          // 4    广播区整体版本号;**从 1 起算**,0 保留给「本组无 Output 在广播」
  u32 lead_select;                 // 8    0=无,1..15
  u32 _pad;                        // 12
  u32 _reserved[12];               // 16..64   填满 cacheline 0(seq 与载荷分离)
  CtrlChannelConfig channels[15];  // 64..544
  char labels[15][100];            // 544..2044  UTF-8、NUL 结尾;≤24 字符最坏 4 字节/字符 + 余量
  char _tail[4];                   // 2044..2048 显式补齐到 64 的整数倍
};
```

  `_tail` 是**显式**补齐:`alignas(64)` 的结构体若不是 64 的整数倍,编译器会隐式补齐(MSVC /W4 C4324),而隐式补齐意味着布局由编译器决定——跨进程共享内存结构不接受这种不确定性。

  **并发口径**:写方 = 本组 `kActive` 的那一个 Output 的 **[M]**(只读观察实例**不写**,避免两个实例抢写让 Input 在两份配置之间抖动);读方 = 各 Input 的 **[M]**,跨进程 **seqlock**,撕裂即沿用上帧、**不自旋**。写侧奇数增量取 `relaxed` + 紧跟一道 `atomic_thread_fence(release)` —— release **store** 只挡「之前的写下沉」,挡不住「其后的载荷写上浮到奇数 seq 之前」,而那正是这里要防的方向(载荷 2KB、跨进程、读写双方分别编译,窗口比进程内的 `PlayheadShot` 宽两个量级)。

  **abi 不变**:布局只在 T06 留白的广播区内新增,既有结构体的偏移/尺寸/段名全部未动;`tests/golden/ipc-layout.txt` 既有行一行没改,只新增两个结构体块。旧 Output 不写广播区 → 新 Input 读到 `config_seq == 0` → 判定「本组没有 Output 在广播」→ 走默认值分支,与旧行为一致,不误把全零当实况;反向(新 Output + 旧 Input)旧 Input 不读该区,无影响。这正是 `config_seq` 从 1 起算的用途。
- **Input → Output 轨道名区([J150];落在同一份广播区预算内,紧跟 `CtrlBroadcast`,不移动、不改写任何既有结构体)**:Input 把宿主经 `updateTrackProperties` 告知的 DAW 轨道名写进**本 channel 那一条**;Output 据此给「用户没改过名」的通道自动填 `channels[].label`(04 §7 步 2)。它**不是**命令环里的 `set_label` 那类 op —— 不经命令环、不直接改 label,填不填、何时填由 Output 决定(规则见 `SCVB_CONTRACT.md` §1.15);字符串型 op 仍不在 v1(见下「命令环」一条)。

| 常量 | 值 | 变化 |
|---|---|---|
| `kCtrlTrackNamesOffset` | **2112**(= 64 + `sizeof(CtrlBroadcast)`) | 新增 |
| `sizeof(CtrlTrackName)` | **128**(×15 条 = 1920 字节,止于 4032) | 新增(仍在 9344 预算内;广播区剩余由 7296 降为 5376 字节) |

```c
struct CtrlTrackName {             // size 128 align 64;×15,channel N 那一条在 2112 + (N-1)×128
  atomic<u32> seq;                 // 0    seqlock:写前置奇 → 写载荷 → 写后 +1(偶);0 = 从未写过
  u32 _pad;                        // 4
  u64 owner_heartbeat_ms;          // 8    写入时本 slot 的 InputSlot.heartbeat_ms(归属判据)
  char utf8[100];                  // 16..116  UTF-8、NUL 结尾;空串 = 宿主没给轨道名
  char _tail[12];                  // 116..128 显式补齐到 64 的整数倍
};
```

  **并发口径**:每条**单写** —— 写方 = **实际持有**该 channel 的那个 Input 的 **[M]**(25Hz 每拍重写,只在 claim 为活跃时写;与命令环同一条 SPSC 纪律);读方 = 本组 `kActive` 的 Output 的 **[M]**(只读观察实例不采信、不改配置)。seqlock 与广播区同款奇偶协议,但写方按条独立:写前把 `seq` **置奇**(`seq | 1`)而不是 `+1` —— 上一任写方死在临界区里留下奇数残值时,`+1` 会让下一次写入在**写载荷期间**呈偶数;读方撕裂即本拍放弃、不自旋。`utf8` 由写方在最后一个完整 UTF-8 序列边界截断(≤ 99 字节,可以长于 label 的 24 码点上限,截到 24 码点是 Output 落 label 时的事);读方把末字节强制成 NUL,并**拒收非严格 UTF-8**(过长编码 / 代理区 / 超 U+10FFFF / 截断的续字节),对端字节不可信。

  **归属判据(为什么不需要谁去清旧条目)**:Output 只在三件事同时成立时采信一条:① 该轨此刻「已连接」(与 UI 连接灯同一判据:`InputSlot.state == 2` 且心跳年龄 ≤ 2000ms);② 条目的 `owner_heartbeat_ms` **等于**该 slot 此刻的 `heartbeat_ms`;③ 名字非空。Input 换通道 / 换组 / 崩溃后,新主人在 claim 时就写了自己的心跳,旧条目随即失配 —— 离开的一方不必清,Output 也不会把上一任的名字填给下一任。Input 断开时 Output 什么都不做,label 停在最后一次的轨道名上。

  **abi 不变**:与上一条同一论证 —— 只在 T06 留白的广播区预算内新增一个块,既有结构体的偏移/尺寸/段名全部未动;`tests/golden/ipc-layout.txt` 既有行一行没改,只新增 `CtrlTrackName` 一个结构体块与一行 `offset ctrl_track_names 2112`。旧 Output + 新 Input:旧 Output 不读这块,Input 写了也无人采信,行为与之前一致;新 Output + 旧 Input:这块全零(`seq == 0` = 从未写过),Output 读不到任何轨道名,label 保持用户设置的样子 —— 两个方向都退化成「没有轨道名」,不拒连、不半兼容。变更文档 `docs/contract-changes/20260928-j150-track-name-auto-label.md`。
- **Output 全局信息小节(J09,细化授权;不改既有字段、不改段名)**:采集开关状态、Output 采样率、失准计数(gapCount/overlapCount/epoch 摘要)等机器可读字段——供 Input 状态灯与自动化验证读取

```c
struct OutputGlobalInfo {          // size 256 align 64
  atomic<u32> capture_enabled;     // 0   采集开关(Input「已布防」显示依据)
  atomic<u32> output_sample_rate;  // 4   Output 采样率
  atomic<u32> flags;               // 8   bit0: output_enabled,其余保留
  u32 _pad;                        // 12
  atomic<u32> gap_count[15];       // 16..76   失准(缺口)计数导出([J59] 15 轨)
  atomic<u32> overlap_count[15];   // 76..136  重叠计数导出
  atomic<u64> epoch_summary[15];   // 136..256 各轨当前 epoch
};
```

- **Input → Output 命令环**(SPSC,每 slot 一条):`{seq, channel, op, value}`,op 全集 = `{kSetPriority, kFpReport}`(v1 冻结,[J36] 以 01 §4.4-c 枚举为准,禁止两端各自发明;`set_label` 等字符串型 op 不在 v1,需 abi+1 增补变长区;[J150] 的 DAW 轨道名不经命令环,走上面的轨道名区);Output 消息线程消费并落 state(唯一真源,ADR-004)。[J46] `value` 字段定型为 **u64**;`kFpReport` 载荷打包 `tile_idx(高16位) | fingerprint 截断(低48位)`,单条记录原子;「跨轨上游延迟汇总」op 不进 v1,入 abi+1 增补清单
- **连接状态灯**:Input 读 OutputSlot.heartbeat + connected_mask;Output 读各 InputSlot.heartbeat
- **健康 Output 判定(J12)**:Input 直通↔静音仲裁的「健康 Output」= OutputSlot 心跳新鲜(≤2000ms 口径)∧ `connected_mask` 含本 channel;检测不到健康 Output → Input 直通(80ms ramp + 5s 滞回,ADR-002 v1)
  - [A-8] `connected_mask` 注(措辞补充,布局 / abi / 写方行为不变,见 `docs/contract-changes/20261011-a8-suspend-not-offline.md`):§1 里「哪些 channel 数据健康」**不要求写头此刻在推进**。走带在跑时,写头冻结(宿主在静音段 / 无 region 处暂停调用该 Input,或用户旁路它)的轨只要槽活跃、心跳新鲜、采样率一致、读方已绑定且未失准,Output 就**保留该位**(挂起 ≠ 掉线),于是 Input 照旧按「健康 Output」静音、写方一恢复读方同块就读到;走带停住时写头冻结 ≥ 500ms 仍清该位(行为同前)。心跳陈旧、失准、停摆看门狗闩住(KI-6)照旧清位。挂起的轨 Output 侧照常报 `suspended`(SCVB_CONTRACT §2.3)
  - [实时瞬时失准] 注(措辞补充,布局 / abi / Input 的判据不变,见 `docs/contract-changes/20261220-realtime-transient-misalign.md`,#459):实时路径上,上面 [A-8] 注里「失准……照旧清位」只指**缺口之后持续读不到**的轨。自 [M] 看到「这一轨计过缺口、此后一块都没读到」起算,满 200 ms(`kMisalignExcludeConfirmMs`)仍一块都没读到、而且读方这时还在计缺口([M] 在满 200 ms 的那一拍或之后又看到新缺口),[M] 才清位并把它移出注入集;移出之后一直不放回,直到 [M] 的失准窗走完(连续 1 s 没看到新缺口;不要求 `misalignCount` 归零,也不要求正向在场 —— 移出的轨不再被读,本来就不可能在场),之后放回、宽限走完仍读不到再清,周期同前。读方一直领先写头、接线错误一类每个推进块都计缺口,清位只比改前晚这 200 ms(两笔缺口的间隔比 [M] 的拍长时,晚到 200 ms 之后的下一笔缺口)。缺口之后又读到了的轨,以及 [M] 在满 200 ms 的那一拍及之后没再看到新缺口(写头停着、换代交接)的轨,**不清位、不移出注入集**:只有读不到的那几块这一轨静音(§2「读」),读回来的第一块从 0 起走约 5 ms 的去咔嗒淡入。`misalignCount` / `gap_count` 与「路由失准」横幅的口径不变。离线不变(见下面离线渲染那一条注:失准的轨本来就不退出读取)。
  - [J95①] `connected_mask` 注(措辞补充,布局 / abi 不变,见 `docs/contract-changes/20261102-offline-first-block-handoff.md`、`20261222-offline-stay-readable.md`):实时路径不变,[M] 按判定置位、清位。Output 离线渲染时:
    - **写方分工**:置位由 Output 的 [A] 做,这一块确实读到了这一轨(或这一轨被面板关着,没东西要读)才置。所以离线下这一位除了「数据健康」还多一层意思:Output 已经接上这一轨。
    - **[M] 只撤不置**:判定不在线或失准就清这一轨;停摆看门狗跳闸、连续无时间线 ≥0.5 秒时清全部位,其中只有连续无时间线会把判定一起清空。看门狗跳闸之后、Output 跑下一块之前,[M] 每拍都清位。离线下清位的条件也比上面 [A-8] 注列的严:走带停住时写头冻结不清位,心跳陈旧连续两拍才算,看门狗 hold 不闩,失准只在缺口之后还没读到过数据时才算。
    - **清位不等于停读**(#473):离线下清位只让 Input 回到直通。心跳陈旧、失准、看门狗跳闸都只清位,Output 接着读:清位之前 Input 静音着写进环里的那几块,只有 Output 读了才有声音。一条轨只在这几种情况下退出读取:槽不再活跃、采样率不一致、读方没绑上、连续无时间线 ≥0.5 秒,以及导出之前就没了的 Input(到 Output 这次 prepare 或最后一拍实时判定为止,取较晚的,心跳已经陈旧、之后也没刷新过;连续两拍陈旧就退出)。导出中途没了的 Input 不再往环里写,写头之后的块读不到,这一轨没声。
    - **Input 什么时候静音**:Input 的判据(本位在 ∧ 槽活跃 ∧ 心跳没确认陈旧 ⇒ 静音)本身不变。Output 也在离线态时,Input 在 Output 读到这一轨之后、自己处理的下一块才静音;宿主让写方提前跑一段时,这个点在时间线上还要再晚这一段。接在 Input 之后的发送听得到 Input 静音之前的原声。Output 还在实时路径上时(只有 Input 这条链被切离线),[M] 照常置位,Input 读到位就静音,这是 KI-4 的形状,本条不改变它。
    - **总线的归属**:Output 这一块读到任何一条启用的轨,就整块替换总线,读到的轨不叠加也不缺,没读到的轨这一块没声。一条都没读到时总线直通:位还没置的 Input 的原声留在总线上,已经静音的 Input 这一块没声;判定里的轨全被面板关着时除外,这时总线给静音,不留原声。所以 Output 一直读不到某一轨时,这条 Input 一直直通,但只有别的轨也都读不到,它的声音才在总线上。
    - **撤和补的先后**:[M] 先发布判定、后清位,[A] 置位之后回头复核这份判定,这一轨已被撤出判定就自己清掉;失准的轨、心跳陈旧但还在读的轨、看门狗跳闸时在读的轨都还留在判定里,[M] 清位之后 [A] 下一次读到会再置回。心跳一直陈旧而 Output 一直读得到时,这一位每拍清一次、下一次读到又置回:总线不受影响(Output 整块替换),接在 Input 之后的发送每拍会听到一小段原声。
    - **prepare 清位**:Output 离线 prepare 时清空全部位(没有 release 的重新 prepare 不走 claim 里的清零,上一轮的位不能留到这一轮)。
    - **走不到这一步的宿主**:只在 `ProcessData` 里报离线的宿主 prepare 时标志还没切:位不清,Input 第一块就可能静音,第一块也可能用 [M] 已发布的判定
  - [实时起播] 注入注(措辞补充,布局 / abi / Input 行为不变,见 `docs/contract-changes/20261103-realtime-play-start.md`):走带停着不到约 5.5 秒(Input 还在 5 秒滞回里静音)再按播放时,从第一块到 [M] 看到走带在跑为止,Output 的 [A] 不等 [M] 置位就读起播判定通过的轨,并整块替换总线。J32 要的确认就是 Input 的 muted 位,这里由 [A] 在第一块自己看。[M] 看到走带在跑之后按原判据接管:它判不可达或没放行注入的轨退出读取(已经置位、这一组又全部静音的除外,见下面「静音即接」)。离线渲染不走这条。
  - [静音即接] 注入注(措辞补充,布局 / abi / Input 行为不变,见 `docs/contract-changes/20261230-muted-handoff.md`,#457):实时路径上,[M] 置位之后,这一组轨的 muted 位都置了时,Output 的 [A] 当块就开始读,不等 [M] 的下一拍。判定是全有或全无:走带在跑时看 [M] 判可达的每一条轨(还没置位的也算),停着时只看已经置了位的;有一条没置 muted 位,就照旧等 [M]([J32] 的 200 ms 兜底不变)。总线还在放原声、读的轨又都是这样由 [A] 先接进来的时候,要等到总线静下来(不高于约 −100 dBFS)、而且至少有一条轨读到了数据,才开始 80 ms 过渡;[M] 先放行了就按 [M] 的来。过渡开始之后,总线上再有别的声音也不退回原声;整组都读不到数据的块照样往原声走,读到了就接着换,不重新等总线静下来。混音里已经有 [M] 放行的轨时,后加入的轨不等总线静下来。Output 被旁路时没有过渡,只看读没读到数据。走带停住、写头冻结满 500 ms 时 [M] 会清位([A-8]),所以起播之后要等 [M] 先置过一次位,不会读到停着时留在环里的内容。离线渲染不走这条。

```c
struct CtrlRecord {                // size 24 align 8([J46]:value 定型 u64;四字段 atomic 化,尺寸/偏移不变)
  atomic<u32> seq;                 // 0    = 记录在写(生产者先写 0 标记),非 0 = 已提交
  atomic<u32> channel;             // 4    目标 channel(1..15)
  atomic<u32> op;                  // 8    底层存储 CtrlOp 的 u32 值
  atomic<u64> value;               // 16   kFpReport 载荷 = (u64(tile_idx) << 48) | (hash & 0x0000FFFFFFFFFFFF)
};

struct CtrlHeader {                // size 64 align 64(cacheline 0;§5「各 header 前两字段 magic/abi」)
  atomic<u32> magic;               // 0   = kScvbMagic
  atomic<u32> abi;                 // 4   = kScvbAbi
  atomic<u32> generation;          // 8   覆盖式重初始化 +1
  u32 _pad;                        // 12
  u32 _reserved[12];               // 16..64
};
struct CtrlRing {                  // size 448 align 64(头 64 + 16×24 记录)
  atomic<u32> write_pos;           // 0   生产者写位置(单调递增)
  atomic<u32> read_pos;            // 4   消费者读位置(单调递增)
  atomic<u32> overflow_count;      // 8   满环丢最旧计数
  u32 _pad;                        // 12
  u32 _reserved[12];               // 16..64  SPSC 索引独占 cacheline 0
  CtrlRecord records[16];          // 64..448  kCtrlRingCapacity = 16;满环 = write_pos - read_pos >= 16
};
```

## 5. 冻结字段与演进

- 段名前缀 `SynchainSCVB.v1.` 与各 header 前两字段(magic/abi)永久冻结;[J66] 组号 `g{G}`(G=1..8)为前缀的变量部分,每组一套完整独立的 registry(InputSlot×15 + OutputSlot×1)/音频环/特征环/控制面,跨组互不可见、互不影响;Input/Output 按各自 state 的 `group_id`(1..8,默认 1)映射到对应组
- 布局改动 → abi+1 且段名 v2,新旧不互认(避免半兼容惨案);abi/版本不匹配的用户可见行为:拒连 + UI 横幅(显示两端版本与升级指引),绝不崩溃、绝不半兼容(J40)
- 采样率不一致(理论不应发生,同一会话同一引擎):Input slot 写入自己的 sample_rate,Output 发现不一致 → 该轨禁用 + UI 错误
- 同一人声轨只能属一组(物理:首个 Input 截断音频);改组 = 释放旧组 slot→按新组重走 claim 生命周期(J66)

### 增补清单(abi+1 时一并落地,现不进 v1)

- AudioRingHeader.epoch_base_samples(J11,消除换代后 validFrom 的 1 块保守损失)
- FeatHeader.run_id、FeatFrame.band_mid(J35)
- 跨轨上游延迟汇总 op(J46)
- `InitResult::kGeometryMismatch`(J81/C11)—— 把「同 abi 下的几何漂移」从 `kAbiMismatch` 拆出单独成码。v1 **不做**:两者的用户可见处置完全相同(拒连 + 升级横幅,J40),区分只有诊断价值而无行动价值,却要在**全段共用**的 `InitResult` 上加值(五类段的所有调用点都得过一遍);理由详见 §6.5

---

> **本节由 masterPlan `constitution/ipc-contract-v0.md` v1.6 §6 逐字转正**(J81 修宪并批;变更文档 `docs/contract-changes/20260825-viz-segment.md`,PR #89 / T44 / 裁决 J75)。
> 结构体尺寸/对齐/字段偏移的**编译期真值**由 `tests/golden/ipc-layout.txt` 冻结,本节与其逐行对拍(`scripts/check-ipc-doc-parity.mjs`)。

## 6. viz 段:`Local\SynchainSCVB.v1.g{G}.viz`(64 KB;G=1..8,v1.6/J81)

第五类共享内存段,为 **SCVB Monitor**(ADR-001 v2.1 第三 VST3 主目标,只读监视插件)提供跨进程只读数据面。每组一份,跨组互不可见。`SegmentKind` **在枚举尾部追加** `kViz`(既有 `kRegistry`/`kAudio`/`kFeat`/`kCtrl` 四值的顺序与数值一字未动)。mac 长度复核:最长 `/SynchainSCVB.v1.g8.viz` = 23 字符 ≤ 31(PSHMNAMLEN)。

- **唯一写方** = 本组 claim 到 OutputSlot 的那一个 Output(`OutputClaimState::kActive`)的**消息线程 [M]**,**30 Hz** 发布(SL-192;原 4 Hz,变更文档 `docs/contract-changes/20260827-viz-30hz.md`)
- **唯一读方** = Monitor 的消息线程,**只读 attach**(`FILE_MAP_READ`),不 claim、无 ctrl 写权、一个字节都不写
- **`processBlock`(音频线程 [A])对本段零写入**

### 6.1 段布局(总 64 KB,全部区块 64 字节对齐)

| 偏移 | 大小 | 区块 | 说明 |
|---|---|---|---|
| 0 | 64 | `VizHeader` | magic/abi 先行 + generation + 几何字段 |
| 64 | 128 | `VizFrame` | seqlock 帧头:序号 + playhead + 循环区 + 窗口 + 四张掩码 + 车道版本号 |
| 192 | 64 | `VizTrackColors` | 15 个轨色索引(u32) |
| 256 | 1920 | `VizCoverage` | 分段 activity 位图,15 轨 × 1024 位 |
| 2176 | 30720 | `VizLanes` | 降采样 pan 车道,15 轨 × 1024 × int16 |
| 32896 | 128 | `VizTrackState` | 每轨当前值:panNow / volDb / widthPct(定点 int16) |
| 33024 | 512 | `VizTrackLabels` | 每轨 32 字节 UTF-8 轨名 |
| 33536 | 32000 | (预留) | 尾部留白,后续增补不改既有偏移 |

**常量**:`column_count = 1024`、`track_count = 15`、`pan_scale = 100`、`kVizPanNone = −32768`、段预算 65536。

```c
struct VizHeader {                 // size 64 align 64(cacheline 0)
  atomic<u32> magic;               // 0    kScvbMagic;初始化完成标志,release-store 后行
  atomic<u32> abi;                 // 4    kScvbAbi(=1,挂总 abi,见 §6.5)
  atomic<u32> generation;          // 8    覆盖式重初始化 +1
  u32 column_count;                // 12   = 1024(几何,magic 发布前写定)
  u32 track_count;                 // 16   = 15
  u32 pan_scale;                   // 20   = 100
  u32 _reserved[10];               // 24..64
};
struct VizFrame {                  // size 128 align 64(seqlock 临界区起点)
  atomic<u32> seq;                 // 0    偶=稳定,奇=写入中
  atomic<u32> playhead_flags;      // 4    bit0 playing / bit1 looping / bit2 loopValid
  atomic<u64> publish_ms;          // 8    发布时刻(steadyNowMs;读侧据此判写方停摆)
  atomic<u64> window_start_samples;// 16   降采样窗口起点(v1 恒 0 = 工程起点)
  atomic<u64> window_span_samples; // 24   窗口跨度(0 = 未 prepare / 无有效窗口)
  atomic<i64> playhead_samples;    // 32   −1 = 无时间线
  atomic<i64> loop_start_samples;  // 40   −1 = 无效
  atomic<i64> loop_end_samples;    // 48   −1 = 无效
  atomic<u32> sample_rate;         // 56   0 = 未 prepare
  atomic<u32> version_active;      // 60   1|2(车道取自哪个版本)
  atomic<u32> playhead_epoch;      // 64   时间线跳变代数
  atomic<u32> track_online_mask;   // 68   bit{N−1} = 该轨启用
  atomic<u32> track_covered_mask;  // 72   bit{N−1} = 该轨有分段
  atomic<u32> track_stereo_mask;   // 76   bit{N−1} = 该轨立体声源
  atomic<u32> lane_revision;       // 80   车道/位图内容版本;只在重算车道时 +1
  atomic<u32> track_lead_mask;     // 84   bit{N−1} = 该轨 lead_lock
  atomic<u32> global_width_plus_one; // 88 全局「最大角度」:0 = 写方未提供;否则 = 定点值+1
  u32 _reserved[9];                // 92..128
};
struct VizTrackColors {            // size 64 align 64
  atomic<u32> index[15];           // 0    调色板槽位(1..15;0=未指定),v1 恒等于轨号
  u32 _pad;                        // 60
};
struct VizCoverage {               // size 1920 align 64
  atomic<u32> bits[15][32];        // 0    每轨 1024 位,LSB 优先
};
struct VizLanes {                  // size 30720 align 64
  atomic<int16_t> pan[15][1024];   // 0    定点 ±10000;哨兵 −32768 = 该轨整条无数据
};
struct VizTrackState {             // size 128 align 64
  atomic<int16_t> panNow[16];      // 0    播放头**所在段**的段值(读回链,非车道采样)
  atomic<int16_t> volDb[16];       // 32   −24..+12 dB(×100)
  atomic<int16_t> widthPct[16];    // 64   0..100 %(×100)
  int16_t _reserved[16];           // 96   索引 15 空置,只为让每个数组按 32 字节对齐
};
struct VizTrackLabels {            // size 512 align 64
  atomic<u32> utf8[15][8];         // 0    每轨 32 字节 UTF-8,NUL 补齐
  u32 _pad[8];                     // 480
};
```

- `VizTrackColors`:值 = 调色板槽位(1..15;0 = 未指定),v1 恒等于轨号(web 侧 `--track-color-1..15`「顺序即轨号」)
- `VizCoverage`:每轨 1024 位,**LSB 优先**(列 i → `bits[i/32]` 的 `bit(i%32)`;web 侧 `word = i>>>5, bit = i&31` 同源)
- `VizLanes`:定点 = `round(clamp(pan, −100, +100) × 100)`,即 ±10000;哨兵 `−32768`(`kVizPanNone`)= 该轨整条无数据
- `VizTrackState`:定点标度同 pan(×100);`panNow ∈ [−100,100]`、`volDb ∈ [−24,12]` dB、`widthPct ∈ [0,100]`;哨兵 `−32768` = 无数据。索引 15 空置,只为让每个数组按 32 字节对齐
- `VizTrackLabels`:每轨 **32 字节 UTF-8**,NUL 补齐;超长按 **UTF-8 字符边界**截断到 ≤31 字节,绝不切出半个多字节序列
- 所有跨进程字段一律 `std::atomic`(§0 总则),含 15×1024 的车道元素 —— relaxed 存取在 x86 上即普通 `mov`,零额外开销,同时消除 seqlock 载荷的形式化数据竞争

⚠ **`panNow` / `volDb` 口径**([SL-363] 起 = **分布图读回链**;**布局未动**,换的是取值方式):这两个标量 = **Output 分布图那一页显示的同一个数**,逐条即 `web/shared/readback.js` 的 `readbackSegsOf`(native 侧同一份口径在 `src/core/output/DistReadback.h`):① 该维**已冻结**(`v{v}_t{tt}_freeze` 的对应位)→ 该版本该轨的**参数当前值**([J85]);② 该**维**是**手动接管常值**([SL-548] / [J162] 起看段上的**显式手动标记**:该轨段表非空且每段都带该维的手动位 —— state 段 flags bit3 = pan / bit4 = vol,只由 `setTrackManual` 的手动接管通道给**被拖的那一维**置位;拖过音量卡箍的轨 vol 命中、pan 不命中,**不论 pan 各段值是否相等**([J131] 起逐维判定)。旧工程兼容:整表无位 ∧ 单段 ∧ `user_edited` ⇒ 两维都命中。见 `docs/contract-changes/20260928-sl548-manual-dim-marker.md`)→ 该值,**不看输出档**;③ 否则 `output_enabled` 为 **ON** → 播放头**所在段**的段值 —— 首段之前回填首段、末段之后保持末段、**段间空隙保持前一段**;④ 否则(输出 OFF,跟随宿主)→ 参数当前值;⑤ 上面取不到段值、而该轨**已连接**(`slotState=2 ∧ heartbeat 新鲜`,§2.3 同款判据)→ 参数当前值([SL-361]);⑥ 其余(未连接,或参数句柄未就绪)= 哨兵 `−32768`。**①/④ 里的「参数当前值」同样过 ⑥ 那道闸**(`connectedMask` 位为 1 且句柄就绪才取参数面;否则同样是哨兵),与 ⑤ 一致 —— 见 `VizPublisher.cpp` 里 `connected ? panParam : NaN` 那一处。<br>⚠ **不再是** `CurveEvaluator` 在播放头精确时刻的求值([SL-363] 之前是)。换掉的理由:曲线求值在**段间空隙**里过了 ramp 中点就切到后一段,而 Output 那一页保持前一段;段边界的 ramp 窗口 `T_eff` 在 gap=0 那一支由限速反推、**最长 6 秒**。用户 v5.6.8 实测「柱子位置明显不对、但一些片段是对齐的」就是这两处。**车道(`VizLanes`)不变** —— 轨迹图画的就是曲线本身,那条线该有 ramp。

### 6.2 降采样口径(冻结语义,读写两侧必须一致)

- 窗口 = `[window_start, window_start + window_span)`,均分 **1024** 列;第 i 列覆盖 `[start + i·span/N, start + (i+1)·span/N)`
- **车道值** `pan[t][i]` = 该轨曲线在**列中心时刻**的求值(**点采样**,不是列内均值),数据源 = 引擎同一个 `CurveEvaluator`(与打印 30 条同源)
- **覆盖位图** `coverage[t][i]` = 该列时间区间与该轨任一 CRVS 分段**有交集**即置 1(保守口径:短于一列的分段不会消失)
- **断线渲染以位图为准**:曲线求值本身会填补空隙(hold/外推语义),只有分段表才是覆盖真源。整轨无分段 → 车道全哨兵 + 位图全 0
- **窗口跨度** = `max(最大分段末端, playhead+1, 60 s)` 向上取整到 **30 s** 边界,上限 24 h。CRVS 里 `t1 = 1<<40` 的「无末端」哨兵只以其 `t0` 参与跨度计算,在位图上一路覆盖到窗口末端

### 6.3 发布节拍

- 帧头标量与 `VizTrackState` 每轨当前值:**30 Hz**(SL-192 升频;原 4 Hz)。实现口径:Output 的**独立 60 Hz 定时器** + 25 ms 闸门下限 ⇒ 每两拍发一帧 = 33.3 ms。闸门刻意**夹在一拍(16.7 ms)与两拍(33.3 ms)之间**并两头留余量 —— 写成 33 ms(= 目标周期本身)只剩 0.33 ms 余量,真机抖动一来就顺延到三拍、频率塌到 20 Hz
- 车道 + 位图 + 轨色(15×1024 次曲线求值):**按需重算** —— CRVS 修订变化 / 活动版本切换 / 窗口跨度变化 / **轨名**变化(`metaRevision`,FNV-1a 64 位)四者之一触发,外加 **30 s 兜底**。**升频不影响本条** —— 稳态下一帧只写帧头 + 每轨当前值(约 380 字节;实测单帧 p50 **1.6 µs**,30 Hz 即 0.005% 一颗核,证据面 = `tests/core/test_viz_publish_cost.cpp`)
- **width 不进 `metaRevision`**:它走帧头段、每帧都刷;掺进去会让「width 被自动化」变成每秒 15 360 次求值

### 6.4 一致性与生命周期

- 整帧 **seqlock**:写方 `seq` 先 +1 变奇 → 写载荷 → 再 +1 变偶;读方读前后两次 `seq`,奇数或不相等即重试(上限 8 次),超限返回 false 由调用方沿用上帧。**读侧全程无锁、无写**
- **owner 线程在首次 `publish()` 时绑定,不是 `open()` 时** —— JUCE/VST3 不保证 `prepareToPlay`(open 的触发点)与 `timerCallback`(publish 的触发点)在同一条线程上;绑错会让此后每次发布被护栏静默挡掉、段永远全零,比不设护栏更难查
- 只读 attach 状态下 `publish()` 是彻底 no-op;`attachReadOnly()` 走 `openExistingReadOnly` + `checkHeaderReadOnly`,**绝不 memset、绝不覆盖式重初始化**(覆盖分支仅限创建者角色)
- viz 段**不用** `SegmentHandle` 的租约 + 500ms 宽限期(那套机制的唯一理由是「音频线程可能仍持有裸指针」,viz 无任何 [A] 访问):否则①读方 release 后仍把段吊住,写方退出后读方永远等不到空态;②宽限期未满就析构会退回「进程退出统一回收」= 每次换组泄漏一份映射。故直接持有 `SegmentView`,`release()` 立即 `unmap`
- claim 态由 Output 的 [M] **每拍**重做:成为 `kActive` 即建段,失去 `kActive` 立刻释放;同组 `kObserver` 实例**既不建段也不发布**(两个写方同推一个 seqlock 会产出「`seq` 是偶数、内容却撕裂」且看起来完全正常的帧)
- Monitor 掉线、崩溃、或从不存在,对 Output 侧**零影响**(无握手、无引用计数、无等待);Output 不在线时 Monitor `attachReadOnly()` 得 `kFailed` → 空态,不崩溃、不重试风暴

### 6.5 abi 策略:挂总 abi,本次**不 +1**

- `VizHeader.abi` 恒 = `kScvbAbi`(= 1),与既有各段同构,复用 `initHeader` / `checkHeaderReadOnly`,J40 的「拒连 + 横幅、绝不半兼容」行为免费得到
- **新增段不触发 abi+1**:「加一个新段」不改任何既有段的一个字节,新旧进程对 registry/audio/feat/ctrl 的互认完全不变。降级路径优雅 —— 旧版 Output 不建 viz 段 → Monitor `attachReadOnly()` 得 `kFailed` → 空态;abi 不符则得 `kAbiMismatch` → 拒连横幅,两者可区分
- **不设独立 `viz_abi`**:独立版本号会造出「registry 认、viz 不认」的半兼容态,正是 J40 要禁的
- **viz 段自身**将来的布局改动与其余各段同规(§5):**abi+1 且段名 v2**
- **[SL-362] `global_width_plus_one`(偏移 88)取自原 `_reserved[0]`,不升 abi、不改段名。** 判定依据:**尺寸与所有既有字段偏移零变化**(`sizeof(VizFrame)` 仍 128,88 之前的字段一个字节没动,`_reserved` 起点由 88 顺延到 92),故不构成 §5 意义上的「布局改动」——§6.1 的尾部留白本就是「后续增补不改既有偏移」的用途。三条 `static_assert`(新字段 == 88、`_reserved` == 92、`sizeof == 128`)是这个判定的机检。
  - **编码**:`vizPackFixed(width, kVizGlobalWidthMin, kVizGlobalWidthMax) + 1`(域是**全局那对 0..150**,**不是** per-track 的 `kVizWidthMin/Max` 0..100 —— 用错会把 101..150 静默夹到 100,见下一条);**`0` = 该写方未提供**。为什么 +1:旧写方覆盖式初始化把这一槽清成 `0`,而 `0` 在定点编码里是**合法宽度**(0% = 全收拢到中央)——直接存定点值的话,新读方配旧写方会把「没这个字段」读成「用户把最大角度调到了 0」,分布图把 15 根柱全挤到中线,**而那看起来像一张正常的图**。
  - **两向降级**(都不拒连、都不半兼容):旧读方把该槽当填充忽略 ⇒ 分布图照 100 画,与本卡之前逐字一致;新读方读到 `0` ⇒ 回落 **100**(= 不缩放,`distGeometry` 的缺省)。
  - **值域 0..150**(`width` 参数的工程量域),与 `VizTrackState.widthPct` 的 0..100 **不是同一个域**。两者**共用 ×100 的定点标度**,但**夹取域必须各用各的**(`kVizGlobalWidthMin/Max` vs `kVizWidthMin/Max`)—— `vizPackFixed` 的第一步就是按量纲夹取,拿 per-track 那对去编全局值会把 **101..150 静默夹到 100**,而那正是用户报的档位区间。**本卡初版就是这么写的**,于是「修了 bug」其实只修了 0..100 那半(复审第 1 轮红旗)。「共用同一套定点标度」这句话不带上「夹取域不同」的限定,就是把人引下去的那句。
- 额外一道几何自检:段内 `column_count`/`track_count`/`pan_scale` 与读方编译期常量不一致时,`attachReadOnly()` 返回 `kAbiMismatch` —— **与 abi 不符刻意同码,不为几何漂移单设返回值**。三条理由:① 同 abi 下的几何漂移是**构建异常,理论不应发生**(它意味着两个二进制用同一个 abi 号编出了不同的编译期常量,属构建/分发出错,不是版本演进的正常态);② **用户可见处置完全相同** —— 两者都是「拒连 + 升级指引横幅」(J40),没有任何一条分支会因病因不同而走不同的恢复路径;③ **区分对用户无行动价值** —— 用户能做的只有换一个匹配的版本,多一个返回码不会让这件事更容易,却要在**全段共用**的 `InitResult` 上加值(五类段的所有调用点都得跟着过一遍)。若将来确有诊断需要,增设 `InitResult::kGeometryMismatch` 已记入 v1.6 修订节的 **abi+1 增补清单**
