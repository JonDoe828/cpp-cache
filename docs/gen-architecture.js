// Generates the architecture diagrams in docs/ from one description, so the
// Chinese and English versions always show the same content.
//
// Usage, from the repository root:
//   node docs/gen-architecture.js docs/architecture.drawio                    # Chinese, plain style
//   node docs/gen-architecture.js docs/architecture-sketch-en.drawio sketch en  # English, hand-drawn style
// Export each page to PNG with the draw.io desktop CLI (-e embeds the diagram,
// -p selects the page, 1 = overview, 2 = layers):
//   drawio -x -f png -e -b 20 -p 1 -o docs/architecture-1-overview.drawio.png docs/architecture.drawio
//
// The layout follows ByteDance's open-source diagrams.
// Page 1 copies KubeBrain docs/images/project_overview.png (client -> cluster of
// leader/followers -> storage) plus the numbered request/response arrow pairs of
// godel-scheduler docs/images/godel-arch.png.
// Page 2 copies KubeBrain docs/images/project_architecture.png (stacked layers with
// module boxes), the side columns of CloudWeGo Hertz/Kitex/Volo (Tool / Common),
// CloudWeGo's "name + one-line description" boxes, and Godel's draw.io palette.
const fs = require("fs");

const esc = (s) =>
  s.replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;").replace(/"/g, "&quot;");

const BLUE = "fillColor=#dae8fc;strokeColor=#6c8ebf;";
const PURPLE = "fillColor=#e1d5e7;strokeColor=#9673a6;";
const S = {
  layer: `rounded=1;arcSize=6;absoluteArcSize=0;whiteSpace=wrap;html=1;${BLUE}verticalAlign=top;align=center;spacingTop=6;fontSize=14;fontStyle=1;connectable=0;`,
  layerLeft: `rounded=1;arcSize=4;whiteSpace=wrap;html=1;${BLUE}verticalAlign=top;align=left;spacingTop=8;spacingLeft=14;fontSize=14;connectable=0;`,
  frame: "rounded=0;whiteSpace=wrap;html=1;fillColor=#FFFFFF;strokeColor=#333333;verticalAlign=top;align=left;spacingTop=8;spacingLeft=14;fontSize=14;connectable=0;",
  module: `rounded=1;arcSize=12;whiteSpace=wrap;html=1;${PURPLE}fontSize=13;spacing=4;`,
  file: `shape=cylinder3;size=10;boundedLbl=1;whiteSpace=wrap;html=1;${PURPLE}fontSize=13;`,
  client: `rounded=1;arcSize=12;whiteSpace=wrap;html=1;${BLUE}fontSize=13;`,
  text: "text;html=1;whiteSpace=wrap;align=left;verticalAlign=top;fontSize=12;",
  edge: "endArrow=classic;endFill=1;html=1;strokeWidth=1.5;strokeColor=#000000;fontSize=12;edgeStyle=orthogonalEdgeStyle;rounded=0;labelBackgroundColor=none;",
};

// Sketch preview: draw.io's own "Sketch" toggle (Format.js sets sketch=1, curveFitting and
// jiggle from Editor.sketchDefault*; font from Editor.sketchFontFamily), coloured like
// CloudWeGo Hertz / Volo: black strokes, white boxes, blue titles, blue hachure backdrop.
const EN = process.argv.includes("en");
const L = (zh, en) => (EN ? en : zh);

if (process.argv.includes("sketch")) {
  const SK = "sketch=1;curveFitting=1;jiggle=2;fontFamily=Architects Daughter;fontSource=https%3A%2F%2Ffonts.googleapis.com%2Fcss%3Ffamily%3DArchitects%2BDaughter;";
  const WHITE = "fillColor=#FFFFFF;strokeColor=#000000;";
  const HATCH = "fillColor=#dae8fc;fillStyle=hachure;hachureGap=6;strokeColor=#3C64C8;";
  const TITLE = "fontColor=#2B50A8;";
  S.layer = SK + S.layer.replace(BLUE, WHITE) + TITLE;
  S.layerLeft = SK + S.layerLeft.replace(BLUE, HATCH) + TITLE;
  S.frame = SK + S.frame.replace("fillColor=#FFFFFF;strokeColor=#333333;", HATCH) + TITLE;
  S.module = SK + S.module.replace(PURPLE, WHITE);
  S.file = SK + S.file.replace(PURPLE, WHITE);
  S.client = SK + S.client.replace(BLUE, WHITE);
  S.text = SK + S.text;
  S.edge = SK + S.edge;
}

const box = (name, desc) =>
  `<b>${name}</b>` + (desc ? `<br><font style="font-size:11px" color="#333333">${desc}</font>` : "");

class Page {
  constructor(id, name) {
    this.id = id;
    this.name = name;
    this.cells = [];
    this.geo = {};
    this.n = 0;
  }
  v(id, value, style, x, y, w, h) {
    this.geo[id] = { x, y, w, h };
    this.cells.push(
      `<mxCell id="${id}" value="${esc(value)}" style="${style}" vertex="1" parent="1">` +
        `<mxGeometry x="${x}" y="${y}" width="${w}" height="${h}" as="geometry"/></mxCell>`
    );
    return id;
  }
  // Edge leaving `src` and entering `dst` at absolute x (vertical) or y (horizontal).
  e(src, dst, label, o = {}) {
    let style = S.edge;
    const g1 = this.geo[src], g2 = this.geo[dst];
    if (o.atX !== undefined) {
      const down = g1.y < g2.y;
      style += `exitX=${(o.atX - g1.x) / g1.w};exitY=${down ? 1 : 0};exitDx=0;exitDy=0;`;
      style += `entryX=${(o.atX - g2.x) / g2.w};entryY=${down ? 0 : 1};entryDx=0;entryDy=0;`;
    }
    if (o.atY !== undefined) {
      const right = g1.x < g2.x;
      style += `exitX=${right ? 1 : 0};exitY=${(o.atY - g1.y) / g1.h};exitDx=0;exitDy=0;`;
      style += `entryX=${right ? 0 : 1};entryY=${(o.atY - g2.y) / g2.h};entryDx=0;entryDy=0;`;
    }
    if (o.align) style += `align=${o.align};`;
    if (o.bg) style = style.replace("labelBackgroundColor=none;", "labelBackgroundColor=#FFFFFF;");
    const pos = o.pos !== undefined ? ` x="${o.pos}"` : "";
    const off = o.off ? `<mxPoint x="${o.off[0]}" y="${o.off[1]}" as="offset"/>` : "";
    this.cells.push(
      `<mxCell id="${this.id}-e${++this.n}" value="${esc(label)}" style="${style}" edge="1" parent="1" source="${src}" target="${dst}">` +
        `<mxGeometry${pos} relative="1" as="geometry">${off}</mxGeometry></mxCell>`
    );
  }
  xml() {
    return (
      `<diagram id="${this.id}" name="${esc(this.name)}"><mxGraphModel adaptiveColors="auto" grid="1" gridSize="10" page="0"><root>` +
      `<mxCell id="0"/><mxCell id="1" parent="0"/>${this.cells.join("")}</root></mxGraphModel></diagram>`
    );
  }
}

// ---------------- Page 1: cluster overview ----------------
const p1 = new Page("overview", L("1 集群总览", "1 Cluster overview"));
p1.v("p1-title", L(`<font style="font-size:20px"><b>cpp-cache 集群总览</b></font><br>一次写请求：① → ② → ③ → ④`,
  `<font style="font-size:20px"><b>cpp-cache cluster overview</b></font><br>A write request: 1 → 2 → 3 → 4`), S.text, 40, 0, 900, 56);
p1.v("p1-client", L(box("客户端", "cpp_cache_cli → TcpKvClient：先试上次的 Leader，选举期间每 50 ms 重试"),
  box("Client", "cpp_cache_cli → TcpKvClient: tries the last known leader first, retries every 50 ms during an election")), S.client, 330, 70, 640, 80);
p1.v("p1-cluster", L(
  "<b>cpp-cache 集群</b>（Raft，3 个节点，成员固定）<br>各节点分开 KV 与 Raft 端口<br>跨节点并行发送 RequestVote 和 AppendEntries",
  "<b>cpp-cache cluster</b> (Raft, 3 nodes, static membership)<br>Separate KV and Raft ports on each node<br>RequestVote and AppendEntries run in parallel across peers"), S.layerLeft, 40, 240, 1220, 250);
p1.v("p1-n2", L(box("节点 2 · Follower", "KV 127.0.0.1:7002<br>Raft 127.0.0.1:7102<br>Raft 共识 + KV 状态机 + 本地缓存（自动选策略）"),
  box("Node 2 · Follower", "KV 127.0.0.1:7002<br>Raft 127.0.0.1:7102<br>Raft + KV state machine + local cache (auto policy)")), S.module, 80, 310, 260, 140);
p1.v("p1-n1", L(box("节点 1 · Leader", "KV 127.0.0.1:7001<br>Raft 127.0.0.1:7101<br>写请求合批，先本地落盘再复制"),
  box("Node 1 · Leader", "KV 127.0.0.1:7001<br>Raft 127.0.0.1:7101<br>Groups writes and persists them before replication")), S.module, 520, 310, 260, 140);
p1.v("p1-n3", L(box("节点 3 · Follower", "KV 127.0.0.1:7003<br>Raft 127.0.0.1:7103<br>Raft 共识 + KV 状态机 + 本地缓存（自动选策略）"),
  box("Node 3 · Follower", "KV 127.0.0.1:7003<br>Raft 127.0.0.1:7103<br>Raft + KV state machine + local cache (auto policy)")), S.module, 960, 310, 260, 140);
p1.v("p1-disk", L("<b>本地磁盘</b>", "<b>Local disk</b>"), S.layerLeft, 40, 560, 1220, 180);
p1.v("p1-disk-caption", L("每个节点一个 Raft 状态文件<br>任期、投票、提交位置、快照、日志",
  "One Raft state file per node<br>Term, vote, commit index, snapshot, log"), S.text, 230, 568, 380, 40);
p1.v("p1-f2", box("data/node2.raft"), S.file, 110, 615, 200, 100);
p1.v("p1-f1", box("data/node1.raft"), S.file, 550, 615, 200, 100);
p1.v("p1-f3", box("data/node3.raft"), S.file, 990, 615, 200, 100);
p1.e("p1-client", "p1-n1", L("① 写请求<br>put / append / erase", "1. Write request<br>put / append / erase"), { atX: 620, pos: -0.3, off: [-80, 0], align: "right" });
p1.e("p1-n1", "p1-client", L("④ 提交并应用后回复", "4. Reply after commit and apply"), { atX: 680, pos: 0.3, off: [75, 0], align: "left" });
p1.e("p1-n1", "p1-n2", L("② AppendEntries<br>复制日志、心跳", "2. AppendEntries<br>replicate log, heartbeat"), { atY: 355, off: [0, -22] });
p1.e("p1-n2", "p1-n1", L("③ 写盘后确认", "3. Ack after persisting"), { atY: 410, off: [0, 14] });
p1.e("p1-n1", "p1-n3", L("② AppendEntries<br>复制日志、心跳", "2. AppendEntries<br>replicate log, heartbeat"), { atY: 355, off: [0, -22] });
p1.e("p1-n3", "p1-n1", L("③ 写盘后确认", "3. Ack after persisting"), { atY: 410, off: [0, 14] });
for (const k of ["2", "1", "3"]) p1.e(`p1-n${k}`, `p1-f${k}`, L("持久化保存", "Durable save"), { bg: true });
p1.v("p1-write", L("Leader 写入路径（磁盘模式）", "Leader write path (file-backed)"),
  S.layer, 40, 754, 1220, 150);
const writeStages = [
  [L("合批", "Group commit"), L("每批最多 16 条<br>只有一条时最多等 1 ms", "Up to 16 entries<br>Wait up to 1 ms for a second request")],
  [L("本地落盘", "Local persistence"), L("后台写盘线程保存整批<br>文件 fsync → rename → 目录 fsync", "Background writer saves the batch<br>File fsync → rename → directory fsync")],
  [L("并行复制", "Parallel replication"), L("只发送已落盘日志<br>Follower 落盘后回 ACK", "Send durable log entries<br>Followers acknowledge after saving")],
  [L("提交", "Commit"), L("当前任期多数派<br>保存 commitIndex", "Current-term quorum<br>Persist the commit index")],
  [L("应用并回复", "Apply and reply"), L("应用线程按序更新 KV<br>按日志索引和任期交付结果", "Apply worker updates KV in order<br>Deliver results by log index and term")],
].map(([name, description], i) => p1.v(`p1-write-${i}`, box(name, description),
  S.module, 60 + i * 240, 790, 220, 64));
for (let i = 1; i < writeStages.length; ++i)
  p1.e(writeStages[i - 1], writeStages[i], "");
p1.v("p1-overlap", L(
  "第 1 批的提交进度已落盘后，第 2 批可以后台写盘，第 1 批同时可以应用并回复。",
  "Once batch 1's commit index is durable, its apply and reply can overlap batch 2's disk write."),
  S.text, 60, 868, 1180, 30);
p1.v("p1-read", L("同一个 Leader 的 GET 路径", "GET path on one leader"),
  S.layer, 40, 920, 1220, 173);
const readGate = p1.v("p1-read-gate", L(box("Leader 读确认", "本轮多数派确认<br>本地应用到 ReadIndex"),
  box("Leader read check", "Fresh quorum confirmation<br>Apply through ReadIndex")), S.module, 60, 975, 232, 74);
const keyRouter = p1.v("p1-read-route", L(box("本地按 key 分流", "状态机持共享读锁"),
  box("Route by key", "Shared state-machine read lock")), S.module, 342, 975, 232, 74);
const shardX = p1.v("p1-read-x", L(box("分片 0 · GET x", "拿分片 0 的锁"),
  box("Shard 0 · GET x", "Take the shard 0 lock")), S.module, 646, 960, 220, 46);
const shardY = p1.v("p1-read-y", L(box("分片 1 · GET y", "拿分片 1 的锁"),
  box("Shard 1 · GET y", "Take the shard 1 lock")), S.module, 646, 1018, 220, 46);
const backing = p1.v("p1-read-backing", L(box("Leader 本地底层 KV", "未命中时回源<br>回源共用一把后端锁"),
  box("Leader's backing KV store", "Cache misses read here<br>Misses share one backing-store lock")), S.module, 940, 975, 300, 74);
p1.e(readGate, keyRouter, "", { atY: 1012 });
p1.e(keyRouter, shardX, "", { atY: 983 });
p1.e(keyRouter, shardY, "", { atY: 1041 });
p1.e(shardX, backing, L("未命中", "Miss"), { atY: 983, off: [0, -12] });
p1.e(shardY, backing, L("未命中", "Miss"), { atY: 1041, off: [0, -12] });
p1.v("p1-read-note", L("命中时直接返回。不同片可并行，同片共用一把锁并排队。",
  "Cache hits return directly. Hits on different shards can overlap. Requests on the same shard share its lock."),
  S.text, 60, 1066, 1180, 24);
p1.v("p1-note", L(
  "• 3 节点里，Leader 和任意一个 Follower 确认落盘就构成多数派。<br>" +
  "• 强一致 GET 由 Leader 处理。它需要本任期的新多数派确认和一条已提交的本任期日志。<br>" +
  "• 候选节点拿到多数票后，先落盘本任期的 no-op，再成为 Leader。落后太多的 Follower 通过 InstallSnapshot 安装快照。<br>" +
  "• 每个节点保存完整 KV 副本，缓存和锁各自在本节点进程内。<br>" +
  "• 每节点默认 4 个本地缓存分片，各片独立选择策略。缓存内容不进快照和 Raft 日志。",
  "• In a three-node cluster, the leader and any one follower form a quorum once both have saved the entry.<br>" +
  "• The leader serves linearizable GETs after fresh quorum confirmation and a commit in the current term.<br>" +
  "• A candidate with a majority persists a current-term no-op before becoming leader. A lagging follower can catch up via InstallSnapshot.<br>" +
  "• Each node keeps a full KV replica. Caches and their locks are local to each node process.<br>" +
  "• Each node defaults to four local cache shards. Each shard picks its own policy. Cache contents stay out of snapshots and the Raft log."),
  S.text, 40, 1107, 1220, 90);

// ---------------- Page 2: module layers inside one node ----------------
const p2 = new Page("layers", L("2 模块分层", "2 Module layers"));
p2.v("p2-frame", L("<b>cpp_cache_node 模块分层</b>（单个节点进程，收到的请求自上而下处理；发出 RPC 时共识层经 IRaftTransport 调网络层）",
  "<b>cpp_cache_node module layers</b> (one node process; inbound requests flow top-down, outbound RPCs go from consensus to network through IRaftTransport)"), S.frame, 20, 20, 1500, 1040);
p2.v("p2-tool", L("工具", "Tools"), S.layer, 40, 80, 220, 960);
p2.v("p2-qa", L("质量保障", "Quality"), S.layer, 1280, 80, 220, 960);
const sideY = [130, 350, 570, 790];
[["cpp_cache_cli", L("命令行客户端", "Command-line client")],
 ["TcpKvClient", L("找 Leader、重试，重试带同一 requestId", "Finds the leader; retries reuse the same requestId")],
 ["raft_benchmark", L("三节点写吞吐与故障切换耗时", "3-node write throughput and failover time")],
 ["cache_policy_benchmark", L("各缓存策略命中率对比", "Hit rates of each cache policy")]]
  .forEach(([n, d], i) => p2.v(`p2-tool${i}`, box(n, d), S.module, 60, sideY[i], 180, 120));
[[L("Catch2 测试", "Catch2 tests"), L("单元、进程内集群、TCP 集群", "Unit, in-process cluster, TCP cluster")],
 ["ThreadSanitizer", L("查数据竞争", "Data races")],
 ["ASan + UBSan", L("查内存错误和未定义行为", "Memory errors and undefined behavior")],
 ["GitHub Actions CI", L("Release / TSan / ASan 三套构建", "Release, TSan and ASan builds")]]
  .forEach(([n, d], i) => p2.v(`p2-qa${i}`, box(n, d), S.module, 1300, sideY[i], 180, 120));

const row = (id, title, x, y, w, items, boxW, height = 130) => {
  p2.v(id, title, S.layer, x, y, w, height);
  const gap = items.length > 1 ? (w - 40 - items.length * boxW) / (items.length - 1) : 0;
  items.forEach(([n, d], i) => p2.v(`${id}-${i}`, box(n, d), S.module, x + 20 + i * (boxW + gap), y + 44, boxW, 70));
};
row("p2-net", L("网络层 · raft_lib", "Network · raft_lib"), 280, 80, 980, [
  ["TcpTransport", L("双端口模式下两个入口各用一个实例", "One instance per ingress in split mode")],
  ["TcpProtocol", L("Raft 和 KV 消息正文编解码", "Raft and KV payload codec")],
  ["TcpSocket", L("长度前缀帧，出站 I/O 用 poll 等待", "Length-prefixed frames, poll for outbound I/O")],
  ["InProcessTransport", L("同进程直连，测试时注入断网", "In-process calls, injectable partitions for tests")]], 220, 290);
p2.v("p2-rx-title", L("<b>配置 --peer-listen 后，每个端口各有一个 Reactor</b>",
  "<b>With --peer-listen, each port has its own Reactor</b>"),
  S.text, 300, 207, 940, 24);
const receivePath = (id, y, listener, workers) => {
  const steps = [listener,
    [L("独立接收线程", "Dedicated receive thread"),
      L("Linux epoll · POSIX poll<br>非阻塞 recv，按连接续读半包", "Linux epoll · POSIX poll<br>Non-blocking recv, tracks partial frames")],
    [L("独立接收限额", "Independent ingress limits"),
      L("连接、缓冲区与完整帧队列", "Connections, buffers and frame queue")],
    workers,
  ].map(([name, description], i) => p2.v(`${id}-${i}`, box(name, description), S.module, 300 + i * 240, y, 220, 56));
  for (let i = 1; i < steps.length; ++i) p2.e(steps[i - 1], steps[i], "", { atY: y + 28 });
};
receivePath("p2-rx-kv", 235,
  [L("客户端端口", "Client port"), L("--listen · KV 请求", "--listen · KV requests")],
  [L("16 个 KV 工作线程", "16 KV workers"), L("最多再排队 16 个 KV 请求", "Up to 16 more KV requests can queue")]);
receivePath("p2-rx-peer", 303,
  [L("Raft 节点端口", "Raft peer port"), L("--peer-listen · 节点间 RPC", "--peer-listen · Peer RPCs")],
  [L("Raft RPC 工作线程", "Raft RPC workers"), L("投票、心跳、日志复制、快照", "Votes, heartbeats, replication, snapshots")]);
row("p2-raft", L("共识层 · raft_lib", "Consensus · raft_lib"), 280, 390, 980, [
  ["RaftNode", L("选举、心跳和多数派读确认<br>各对端独立投票和复制", "Elections, heartbeats and quorum reads<br>Vote and replication workers per peer")],
  ["RaftCore", L("日志匹配、提交和快照<br>复制只使用已落盘的日志", "Log matching, commit and snapshots<br>Replicates the durable log prefix")],
  [L("合批协调线程", "Group commit worker"), L("追加日志前再次检查超时<br>按日志索引和任期登记结果", "Rechecks deadlines before append<br>Tracks results by log index and term")],
  [L("应用线程", "Apply worker"), L("按序应用已持久提交的日志<br>交付结果时使用独立的短时锁", "Applies durable commits in order<br>Delivers results under a short-lived lock")]], 220);
row("p2-sm", L("状态机层 · storage_lib", "State machine · storage_lib"), 280, 540, 480, [
  ["KvStateMachine", L("多片模式下 GET 持共享读锁<br>按序应用和请求去重", "Shared lock for multi-shard GETs<br>Ordered apply and deduplication")],
  ["KvCodec", L("命令与快照编解码", "Command and snapshot codec")]], 210);
row("p2-persist", L("Raft 持久化 · raft_lib · IRaftStorage", "Raft persistence · raft_lib · IRaftStorage"), 780, 540, 480, [
  ["FileRaftStorage", L("后台线程按序保存 Raft 状态<br>文件 fsync → rename → 目录 fsync", "Background writer saves Raft state<br>File fsync → rename → dir fsync")],
  ["MemoryRaftStorage", L("同步保存到内存<br>用于测试和基准", "Inline saves in memory<br>Used for tests and benchmarks")]], 210);
row("p2-store", L("存储层 · storage_lib · IKvStore", "Storage · storage_lib · IKvStore"), 280, 690, 980, [
  ["CachedKvStore", L("默认按 key 分 4 片，各片一把锁<br>同一锁保护回填和写入",
    "Four key-based shards by default<br>Each shard lock protects refills and writes")],
  [L("Auto 选策略", "Auto policy"), L("每片从 LRU-K 起步<br>每 4,096 条片内样本回放六种策略<br>读命中数更高才切换",
    "Each shard starts with LRU-K<br>Replays 6 policies per 4,096 local operations<br>Switches only for more read hits")],
  ["InMemoryKvStore", L("每节点保存完整 KV 副本<br>缓存未命中共用后端访问锁", "One full KV replica per node<br>Cache misses share a backing-store lock")]], 300);
row("p2-cache", L("缓存层 · 公开头文件 include/cache/ · ICachePolicy", "Cache · Public headers in include/cache/ · ICachePolicy"), 280, 840, 980, [
  ["LruCache", L("公开入口 LruCache.h", "Public header LruCache.h")],
  ["LfuCache", L("频次桶，带老化", "Frequency buckets with aging")],
  ["ArcCache", L("自适应，带幽灵表", "Adaptive, with ghost lists")],
  ["LruKCache · LfuKCache<br>ArcKCache", L("公开入口 KCachePolicies.h", "Public header KCachePolicies.h")],
  ["ShardedCache", L("通用分片包装<br>含 LRU、LFU 分片入口", "Generic sharding wrapper<br>Includes sharded LRU and LFU")]], 176, 200);
p2.v("p2-cache-internal", box("cache/internal/", L(
  "KAdmissionCache.h · K 次访问后进入主缓存　|　Sharding.h · 计算分片数和 key 路由",
  "KAdmissionCache.h · Admission after K accesses　|　Sharding.h · Shard count and key routing")),
  S.module, 300, 969, 940, 53);

fs.writeFileSync(process.argv[2], `<mxfile host="drawio">${p1.xml()}${p2.xml()}</mxfile>`);
console.log("wrote", process.argv[2]);
