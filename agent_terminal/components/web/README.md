# web

本地 Web 控制台：状态查看、继电器控制、配网（HTTP :80）。手机端为主，微信式布局。

## 职责

- 托管一个 httpd 实例，AP（10.10.10.10）和 STA 的局域网 IP 访问同一套页面
- 页面由编译进 flash 的静态文件组成（`www/index.html` + `www/app.css` + `www/app.js`，
  配网页 `www/provision.*`，两个页面共用的扫描控件 `www/netscan.js`），
  前端自己切换视图，不依赖文件系统
- 状态：`/api/status` 返回 JSON，页面用 JS 每 2 秒轮询
- 控制：`/api/relay` 操作两路继电器
- 任务：`/api/tasks` 列出任务，`/api/task/delete` 与 `/api/task/pause` 清理任务
  （**只能看和删，不能建** —— 建任务要走会话，让模型调工具）
- 配网：表单提交 SSID/密码 → `net_submit_credentials()`（先试后存，失败回滚）
- 断网：`/wifi/disconnect` → `net_disconnect()`（断开并清凭据，不再自动重连）
- **登录鉴权**：除配网页外的一切都要先登录（见下面「登录与鉴权」一节）
- 强制门户：未注册路径一律 302 到 `http://10.10.10.10/provision`，手机网关探测时自动弹配网页
  （Location 固定用热点 IP，**不能**用 Host 头 —— 那是手机的探测域名）

## 页面结构

单页应用，五个视图，前端路由（`app.js` 里的 `stack` 维护）：

| 视图 | 入口 | 内容 |
|---|---|---|
| 实时 | 底部 Tab 1 | 状态与网络信息（合并在蓝色身份卡里，**网络信息只有一行 `SSID -37dBm`**）、环境温度（64px 大字 + 最近两分钟的温度曲线）、继电器开关、**屏幕亮度滑块**（页面最下面） |
| 会话 | 底部 Tab 2 | **智能体聊天**：顶部洋红身份卡（标题「智能体会话」+ **标题右侧一个圆形状态灯**：绿=模型可用，红=有问题；下面一行显示**当前用的模型名**）+ 聊天气泡流（用户气泡近黑底白字、AI 气泡浅灰底，**气泡宽度贴着文字长度**，**AI 的回复按 Markdown 渲染**）+ 底部微信式输入条。**模型动手做的事会以 `⚡ …` 开头单独成行**（如「⚡ 继电器 1 已吸合（通电）」）—— 那是设备端写的执行记录，不是模型编的 |
| 任务 | 底部 Tab 3 | 任务列表：**一个用户需求一张卡片**（类型徽章「定时/条件/流程」+ 任务栏序号，需求里的每个分支一行，写成「**具体时刻 + 动作**」，如 `2026-12-05 15:32 关闭继电器`；循环任务在时刻前加小标「每天一次」），右侧两个按钮（暂停/恢复、删除）作用于整张卡片。**卡片上不显示用户原话** —— 「一分钟后关闭继电器」这种相对说法放在任务栏里会让人误判什么时候执行。**任务只能在会话里让智能体建**（网页不提供「新建」），页面上只做查看与清理。顶部珊瑚橙身份卡的**右上角显示设备实时时间**（`HH:MM:SS`） |
| 设置 | 顶栏右上角滑块图标 | 「配置网络」+ 「模型配置」+ **「管理密码」**三个入口（各自是二级页），底部一个「退出登录」按钮。「管理密码」那一行右侧显示**还在用初始密码 / 已修改** |
| 模型配置 | 设置 → 模型配置 | **模型接入**：带编号的四个字段（① **模型厂家** 下拉：MiniMax / DeepSeek / GLM（智谱）/ Kimi（月之暗面）/ 豆包（火山方舟）/ 千问（阿里 DashScope）/ 自定义 —— 选一家就把下面的接口地址和模型名**自动填好**，两个框都还能手改；② 模型名 可留空 / ③ 接口地址 可留空 / ④ API Key 必填）。**顶栏右上角有「测试」按钮**（只在这一页出现，顶替设置按钮的位置），点一下就用当前表单的值测一次通不通，不保存。设置页那一行右侧显示配置摘要（已配置（末尾 xxxx）/ 未配置） |
| 网络配置 | 设置 → 配置网络 | **扫描附近 WiFi**（点热点就地填密码，密码框有显示/隐藏按钮；已连接的那个标「已连接」，点它就是断开） |
| 管理密码 | 设置 → 管理密码 | 改管理口令：新密码 + 确认新密码（各带显示/隐藏按钮），保存后**全部会话作废**，跳回登录页重新登录 |

**任务页橙框右上角显示设备实时时间**（`2026-12-03 21:43:59`）：数据来自 `/api/status` 的 `time`
字段（设备自己的时间，UTC+8 —— 和任务卡上的具体时刻是**同一个时钟**，
不会一个按电脑的时间一个按板子的时间）。**带年月日** —— 任务栏上要能看出
「哪一天几点」，不然「明天9点」这类任务没法跟「今天9点」区分开。
页面本来就 2 秒轮询一次 `/api/status`，跟着一起刷新，不用另开请求。
⚠️ 数字用 `font-variant-numeric: tabular-nums`（等宽）—— 秒数跳动时整行不会左右抖。
⚠️ 板子**还没校过时** `time` 是空串，前端显示 `--:--:--`，别显示个假的 `00:00:00`。

## 两种形态：配网页与控制台

同一个 httpd，**按设备状态自动切换**，客户端不用区分：

| 设备状态 | 访问什么 | 看到什么 |
|---|---|---|
| **没连上外网**（`net_sta_connected()` 为假） | `/`、`/provision` | **配网页**：附近网络列表 → 选网络 → 填密码 → 连接 |
| **已连上外网** | `/` | **控制台**：实时 / 会话 / 任务 / 设置 |

配网页（`www/provision.html` + `provision.css` + `provision.js`）的结构照
`ESP32-WROOM-32E/multi_zone_thermo` 的配网页：网络列表卡（头部带扫描按钮、当前连接条、
热点行带信号强度与锁图标）→ 选中热点**就地展开**密码表单 → 页脚写热点名与 `10.10.10.10`。
视觉沿用本项目的 MiniMax 设计系统（复用 `app.css` 的令牌与基础组件）。

**扫描不自动触发**：ESP32 单射频，扫描那几秒 SoftAP 发不出信标，手机会当场掉线。
所以只有用户点了「扫描网络」才扫（`/api/scan?start=1` 发起，`/api/scan` 取结果）。

**扫描控件是两个页面共用的一份实现**：`www/netscan.js` 暴露 `window.NetScan`
（`scan()` / `renderAps()` / `closeForm()`），控制台的「配置网络」和配网页都调它，
热点列表、密码表单这套 UI 不写两遍。样式同理放在 `app.css` 里
（`.ap-row` / `.ap-form` / `.strip` / `.card-head`），`provision.css` 只留页面专属部分。

**控制台的「配置网络」也能扫热点**：只有一个扫描卡。
**没有手动输入框**：隐藏 SSID 的热点扫不到，要连只能自己想办法（比如把热点改成可见的），
所以页面里不提供手填入口。
**当前连接的信息不在这页**，实时页的蓝色身份卡里已经有（状态 + 一行 `SSID -37dBm`）——
网络信息直接排在状态标题下面，不再单开一张白卡。
**断开连接的做法**：扫描后，正在连的那个热点会标上「已连接」，
点它就是断开（不再重复连一次）。断开后设备回到未联网状态，
`/` 自动切回配网页，用户连热点就能重新配网。
换网后设备的局域网 IP 可能变，页面会轮询到新地址并跳过去；跳不过去就提示走热点。

**密码框有显示/隐藏按钮**（`netscan.js` 里的 `.pw-toggle`）：**纯文字按钮**「显示 / 隐藏」，
点击在 `type="password"` 与 `type="text"` 之间切换，同时更新 `aria-label` 与 `aria-pressed`。
控制台和配网页共用这一个控件。

**点已连接的网络会展开表单，不是直接断开**：表单里回填之前保存的密码
（`GET /api/creds` 取），点「显示」就能直接看见，按钮是「取消 / 断开连接」；
未连接的网络按钮是「取消 / 连接」，密码框为空。

> ⚠️ `/api/creds` 会把 WiFi 密码明文交给页面。**登录之后**才给（要过门禁），
> 但同一个局域网里拿到密码的人还是能连进这个 WiFi —— 风险面从「整个设备」缩到「这个网络」。

**配网热点会随网络自动开关**（在 `net` 层实现）：连上外网热点关掉，外网断了立刻开回来。

布局：顶栏（标题「智能体终端控制台」+ 右侧设置按钮）+ 内容区 + 底部三键 Tab。
二级页（设置、网络配置）隐藏底部 Tab，顶栏左侧出现返回箭头，**右上角的设置按钮同时收起来**
（`is-off` 只隐藏、保留占位，标题才始终居中）—— 进入设置页不该再看到一个「设置」入口。
顶栏右侧的入口是**滑块图标**（不是齿轮）：滑块表示「调整」，比默认齿轮少一分模板味。

**路由用 URL hash**（`#live` / `#session` / `#task` / `#settings` / `#wifi` / `#llm` / `#password`）：
刷新后停留在原视图、深链直达都走同一条路。
切换视图**只替换当前这一条历史记录**（`history.replaceState`），不往 history 栈里堆；
返回箭头**按视图自己的 back 目标直接跳转**（`VIEWS[view].back`），不吃 history 栈。
栈式返回在这里是错的：栈会是 `[#live, #settings, #wifi]`，在设置页按返回会退回 `#wifi`，
两个二级页之间来回打转，看着就像「返回不了」。
板子掉线时轮询失败会明确显示「无响应」，不会让满屏 `--` 装成正常状态。

**模型状态灯在会话页的标题右边**：绿=模型可用，红=有问题（鼠标悬停能看到原因）。
颜色**以设备为准** —— 设备记着最近一次调用/测试的结果（见 `components/llm` 的 `llm_health_get`），
网页不自己猜。灯的状态跟着 `/api/status` 走（页面本来就 2 秒轮询一次），
所以什么时候切进会话页都是最新的 —— 不用另开请求，也不用事件通知。
「模型」那一行显示的是**当前用的模型名**（从 `/api/llm/key` 拿）。

**从哪儿进设置，就退回哪儿。** 设置页的 `back` 目标不是写死的视图名，
而是函数 `() => settingsFrom` —— 进设置前在哪个顶层页（实时 / 会话 / 任务），
返回箭头就退回那一页，点右上角进设置时记在 `settingsFrom` 里。
会话 → 设置 → 模型配置 → 返回 → 设置 → 返回，整条链回到最初的会话页。
（来源只记在内存里：在 `#settings` 上刷新一下来源就丢了，退回实时页 —— 这是可接受的兜底。）

## 视觉规范

按仓库根目录 `DESIGN-minimax.md`（MiniMax 设计系统）落地，改样式时以那份规范为准：

- **表面**：白底画布 `#ffffff`，分区用 `surface #f7f8fa`，分隔线 `hairline #e5e7eb`
- **文字**：`ink #0a0a0a`（主）、`charcoal #222222`（正文）、`slate #45515e`（次要）、`stone #8e8e93`（弱化）
- **主 CTA**：近黑药丸按钮 `#0a0a0a` + 白字，按压态 `#222222`
- **形状**：按钮/徽章/分段控件一律 `rounded-full`；白卡 16px（`rounded-xl`）、身份卡 32px（`rounded-hero`）——
  两种半径同屏出现是这套设计的视觉签名
- **品牌色只用于身份卡**：实时=蓝 `#1456f0`、会话=洋红 `#ea5ec1`、任务=珊瑚 `#ff5530`；
  普通按钮与正文一律不碰品牌色（聊天页的发送按钮就是近黑主 CTA）
- **输入区照微信/QQ 的结构**（用户明确要求）：整条浅灰底（`--surface-soft`）通栏、
  白底小圆角输入框（`--r-md`，单行 40px 起、随内容长到 132px）、
  右侧方角发送按钮（近黑、64×40）。
  输入条用负 margin 通栏并下探 24px 贴住底部导航，日志区因此多留 28px 底部内边距，
  免得最后一条消息被输入条盖住
- **气泡宽度贴着文字长度**（`width: fit-content`）：不写这一句，块级元素会一律占满
  `max-width: 86%`，短消息也拉成一条大板。输入框则随打字自动长高
  （`autoGrow`，上限 132px ≈ 5 行，再多就内部滚动）
- **AI 的回复按 Markdown 渲染**（`chat.js` 的 `renderMarkdown`）：模型爱写
  `**粗体**`、`# 标题`、`- 列表`，原样显示就是满屏符号 + 一堆空行，
  气泡又宽又高，看着像没渲染完。支持 `**粗体**`、`*斜体*`、`` `代码` ``、
  `#`~`######` 标题、`-`/`1.` 列表、段落。
  **模型输出是不可信输入 —— 先转义再拼标签**（`escapeHtml`），
  绝不让它把 `<script>` 带进页面。
  渲染后的 HTML 自己管换行，所以 `.bubble.ai` 不能留 `white-space: pre-wrap`
  （源码里的换行会变成一个个空行）；段落间距靠 `p` 的 margin（8px），不是空行。
- **字体**：DM Sans（Inter / PingFang SC / Microsoft YaHei 回退），中文仍走系统字体
- **动效**：150ms ease，无重阴影，靠 1px hairline 边框分层
- **移动端**：表单控件高 44px、圆形图标按钮 36px，安全区用 `env(safe-area-inset-*)`

### 质量门禁

页面用 Hallmark 的 `sloplint` 卡着（`.claude/skills/hallmark/scripts/sloplint.mjs`）：

```bash
# 控制台
node .claude/skills/hallmark/scripts/sloplint.mjs \
  agent_terminal/components/web/www/index.html \
  agent_terminal/components/web/www/app.css \
  agent_terminal/components/web/www/chat.css --scope app

# 配网页（要带上它实际加载的两张样式表）
node .claude/skills/hallmark/scripts/sloplint.mjs \
  agent_terminal/components/web/www/provision.html \
  agent_terminal/components/web/www/app.css \
  agent_terminal/components/web/www/provision.css --scope app
```

改完样式必须重跑，当前基线是 **0 FAIL / 0 WARN**。CSS 首行的 Hallmark stamp 记录了
本项目的豁免（纯白画布、MiniMax 自带的非 4 倍数间距）与已驳回的告警，改样式时不要删它。
注意：`app.css` 的 7b 豁免理由**不能和 `provision.css` 写一样的措辞**，
同一次运行里理由重复会被判「reason reused」而驳回。

无障碍底线（会被判 FAIL）：装饰性 `<svg>` 必须带 `aria-hidden="true"`；
所有颜色与字体只能来自 `:root` token；`html`/`body` 必须有 `overflow-x: clip`；
每个交互元素要有 `:focus-visible`；动画要有 `prefers-reduced-motion` 降级。

## 对外接口

```c
esp_err_t web_start(void);   /* 必须在 net_init() 之后调用 */
```

## 路由

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/` | 控制台页面（内嵌 HTML）。**要登录**（未登录 302 到 `/login`）。设备没连外网时给配网页（免登录） |
| GET | `/login` | **登录页**（免登录）。已经在登录态时页面自己跳回 `/` |
| POST | `/login` | 表单 `u`（用户名，固定 `admin`）+ `p`（口令）。成功回 `{"ok":true}` 并下发会话 Cookie；失败回 `{"ok":false,"msg":"…"}` |
| GET | `/logout` | 作废当前会话并 302 回 `/login` |
| GET | `/api/auth` | JSON：`{"logged_in":bool,"default_password":bool}`。**免登录**（登录前也要能问） |
| POST | `/api/password` | 表单 `new1`（新口令，至少 4 位）。**要登录**。改完全部会话作废（含当前） |
| GET | `/app.css` | 页面样式（控制台与配网页共用；模型配置页的样式也在里面） |
| GET | `/app.js` | 控制台脚本 |
| GET | `/provision` | 配网页 |
| GET | `/provision.css` | 配网页样式（页面专属部分） |
| GET | `/provision.js` | 配网页脚本 |
| GET | `/netscan.js` | 扫描控件脚本（控制台与配网页共用） |
| GET | `/chat.css` | 聊天界面样式 |
| GET | `/chat.js` | 聊天界面脚本 |
| GET | `/api/scan` | JSON：`scanning` 是否在扫、`aps[]` 附近热点。带 `?start=1` 表示发起扫描 |
| GET | `/api/creds` | JSON：设备上已保存的 WiFi 凭据 `{"ssid":"…","password":"…"}`，用来在页面里回填密码 |
| GET | `/api/status` | JSON：联网状态、IP、SSID、RSSI、温度、两路继电器、热点 SSID/IP、**热点是否开着**（`ap_on`）、会话状态、**当前背光亮度**（`bl`）、**模型健康状态**（`llm_ok` = 模型现在能不能用，`llm_reason` = 出问题的人话原因）、**设备时间**（`time` = `2026-12-03 21:43:59`，UTC+8；**还没校过时是空串**，前端显示 `--:--:--`）。**已连外网时要登录**；设备没连外网时免登录（配网页要读它看有没有连上） |
| POST | `/wifi` | 表单 `ssid` + `password`，提交新凭据 |
| POST | `/wifi/disconnect` | 断开当前 WiFi 并清除凭据（响应发完 500ms 后才真断） |
| POST | `/api/relay` | 表单 `id`（1/2）+ `on`（1/0） |
| POST | `/api/backlight` | 表单 `duty`（0~100），设置屏幕背光亮度（存 NVS，重启保持） |
| GET | `/api/tasks` | JSON：`{"tasks":[…],"count":n,"rule_count":n,"time_valid":bool}`，**按需求组**列出的任务（`count` 是需求条数，`rule_count` 是底层规则条数；`time_valid=false` 表示还没校时，到期时刻算不出来）。每个需求含 `id`/`seq`/`title`/`types[]`/`state`/`once`/`rules[]`（`seq` 是任务栏里的序号，第几号，给用户看的；`id` 是内部组号，删除/暂停用它。`once=true` 表示这条需求是一次性的，做完卡片就消失；`false` 表示循环任务，常驻任务栏），每条规则含 `id`/`type`/`state`/`desc`/`due`/`when_text`/`act_text` 等（`due` 是「2026-12-05 15:32」这种带年月日的具体时刻；`when_text` 是「每天一次」这类规律，`act_text` 是纯动作 —— 前端把 `due` 和 `act_text` 排成一行。条件任务没有 `due`，前端就显示 `when_text`。流程任务的 `act` 是「流程」、`act_kind` 是 `flow`，步骤摘要看 `desc`/`act_text`） |
| POST | `/api/task/delete` | 表单 `id`（**组号**），删掉整条需求 |
| POST | `/api/task/pause` | 表单 `id`（组号）+ `paused`（1/0），暂停/恢复整条需求 |
| POST | `/api/chat` | 表单 `text`，提交一次提问。**立刻返回**，不等模型 |
| GET | `/api/chat/poll` | JSON：`{"text":"…","done":bool,"error":bool,"active":bool}`，当前回答的增量文本 |
| GET | `/api/llm/key` | JSON：`{"configured":bool,"suffix":"…","endpoint":"…","model":"…"}`，模型 Key 是否已配（**只报末尾几位，不回显明文**）+ 当前生效的端点与模型名 |
| POST | `/api/llm/key` | 表单 `key`（必填）+ `endpoint` / `model`（可选，**各自独立**：留空 = 回到固件默认值，不带这个字段 = 不动它）。存进 NVS，**存完顺手发起一次连通性测试**（返回 `test_started`） |
| POST | `/api/llm/test` | 表单 `key` / `endpoint` / `model`（都可省略 = 用设备里存的；带了就临时用、不落盘）。**只发起测试**，返回 `{"ok":true,"started":true}` |
| GET | `/api/llm/test` | 取测试结果：`{"done":false}` = 还在跑；`{"done":true,"ok":true,"reply":"正常"}` 或 `{"done":true,"ok":false,"error":"…"}` |
| POST | `/api/llm/key/clear` | 清除 NVS 里的模型 Key |
| GET/HEAD | `/*` | 未登录且已连外网 → 302 到 `/login`；否则 302 到 `http://10.10.10.10/provision`（强制门户） |

## 依赖

- `esp_http_server`：HTTP 服务
- `net`：联网状态、IP、凭据提交、附近热点扫描
- `relay`：两路继电器读写
- `sensor`：温度
- `app`：会话状态（`app_state()` / `app_state_name()`）
- `agent`：智能体会话（提问、回答进度）
- `llm`：模型 API Key 的存取
- `mbedtls`：算口令的 SHA-256（**走 PSA 接口**，mbedTLS 4.x 里 `mbedtls_sha256()` 已被移除）
- `nvs_flash`：存口令哈希

## 登录与鉴权

实现放在同组件的 `web_auth.c` / `include/web_auth.h`，思路照
`ESP32-WROOM-32E/multi_zone_thermo` 的 `web_server_auth.c`。

**三条安全约定**：

1. **口令只存哈希**。SHA-256 的小写十六进制存进 NVS 命名空间 `agent_auth`
   （键 `pwd`），**不存明文**，也不回显给前端。
   另有键 `def` 记着「是不是还在用出厂初始口令」—— 初始口令是公开的，
   页面必须提示用户去改。
2. **会话只在内存里**（最多 4 条，有效期 7 天）。设备重启即失效 ——
   宁可让人重新输一次口令，也不要让一份长期有效的令牌躺在 flash 里等着被人捡走。
   令牌用 `esp_fill_random()` 生成，Cookie 名 `at_sid`，
   带 `HttpOnly`（脚本读不到）与 `SameSite=Strict`（跨站请求带不上会话）。
3. **改口令不要旧口令**（已经登录本身就证明了身份），但**改完全部会话作废**（含当前）。
   不校验旧口令之后，会话就成了唯一的身份凭证：万一口令被别人改了，
   机主下次操作会被弹回登录页，立刻就能发现异常。

**免登录的路径**（`path_is_public()`）：`/login`、`/logout`、`/api/auth`、
配网页那套（`/provision*`、`/netscan.js`、`/api/scan`、`/wifi`）、
控制台的静态资源（`/app.css` 等）。

**为什么配网页免登录**：设备没连外网时用户就是来配网的，拦他登录没有意义
（初始口令是公开的，拦了也拦不住谁）。**配网页能做的事只有「连 WiFi」**，
控不了继电器、读不到模型 Key。

**门禁怎么生效**：`require_login()` 在 handler 之前跑 ——
页面回 302 到 `/login`，接口回 401 JSON（前端据此跳登录页）。
需要登录的 handler 用 `AUTHED(fn)` 宏包一层，路由表里挂 `fn_authed`，
**handler 本身不写门禁代码**。

**`/api/status` 是唯一按状态放行的**：设备没连外网时免登录（配网页要读它看有没有连上），
连上外网就要登录。

**连续 5 次密码错误 → 锁 30 秒**，不给线上穷举留窗口。

**改口令之后前端跳回 `/login`**：会话已经作废了，留在控制台上只会一直 401。

**忘了密码怎么办**：**目前没有兜底** —— 只能重新烧录固件（会连带清掉 NVS 里的口令）。
参考工程那种「物理长按 BOOT 恢复出厂口令」的机制本项目还没有，以后再补。

### 前端逻辑测试

`app.js` 的路由（视图切换、返回目标）和 `chat.js` 的「提问 → 轮询 → 气泡逐段更新」
都用最小 DOM 桩在主机上跑：

```bash
components/web/test/run_dom_test.sh
```

不需要浏览器也不需要设备在线。改前端交互后先跑这个。
路由测试钉的是「从哪儿进设置就退回哪儿」这条规则 —— 改 `VIEWS` 的 `back` 目标前先看它。

### 聊天为什么是「提交 + 轮询」而不是一条长连接

`POST /api/chat` 只把问题交给 `agent` 的会话任务就返回，`GET /api/chat/poll` 拿增量文本。
ESP-IDF 的 httpd 是单任务的：handler 一旦阻塞几十秒，整个 Web 服务（连实时页的温度曲线）
都会跟着停。轮询换来的就是「模型思考期间其它接口照常响应」。

代价是「流式」的颗粒度是 250ms —— 对聊天来说足够顺。

**模型连通性测试也是这个套路**（`POST /api/llm/test` 发起 → `GET /api/llm/test` 取结果）：
不光是「别卡住 Web 服务」，更是因为 **httpd 任务的栈只有 6144 字节**，
在 handler 里直接发 HTTPS 会做 TLS 握手 → 爆栈 → `Stack protection fault` → 设备重启。
所以模型请求一律走 `agent` 的会话任务，handler 只负责发起和取结果。

### ★ 2026-12-03：`/api/chat/poll` 改成「分块转义 + 分块发送」

原来这个接口一次性 `malloc(strlen(text)*6 + 128)` 再拼好整个 JSON 发送 ——
**最长 24KB，而且浏览器每 250ms 轮询一次**。两个后果：

1. **24KB 大于堆的最大连续块**（当时只有 23.5KB）→ 回复一长就申请失败，
   页面直接 500「内存不足」；
2. 即使申请得到，也是全项目最大的、每 4 次/秒的反复分配 —— 头号碎片来源。

现在改成**分块转义、分块发送**（`httpd_resp_sendstr_chunk`）：
只用一块 512 字节的小缓冲，内存占用恒定，长短回复都一样。
切块要落在 **UTF-8 字符边界**上，否则多字节汉字被劈开、浏览器的 JSON 解析会失败。

另外 `agent_reply_t`（4KB 文本）原来放在 httpd 那 6KB 的栈上，几乎占满 →
现在快照放**静态区**（`s_poll_rep`），并用一把 web 自己的锁保护
（httpd 允许多个连接并发，两个轮询同时来会互相踩）。

## 设计约定

- **页面用 `EMBED_FILES` 编译进 flash**，不挂文件系统 —— 4MB flash 上 spiffs 分区留给以后。
  源文件在 `www/` 下，是真正的 HTML/CSS/JS，可以直接用编辑器改，改完重新编译即可。
- **嵌入符号名按文件名生成**：`_binary_<文件名去扩展名>_start` / `_end`。
  IDF v6 的 `target_add_binary_data()` 只取 basename，所以 `www/index.html` 对应
  `_binary_index_html_start`（不带 `www_` 前缀）。
- **页面不注入配置值**：热点 SSID/IP 等通过 `/api/status` 下发，HTML 保持纯静态。
- `uri_match_fn = httpd_uri_match_wildcard`，精确路由先注册，`/*` 最后注册
  —— httpd 按注册顺序取第一个匹配的 handler，所以通配符必须垫底。
- `max_open_sockets = 4` + `lru_purge_enable = true`，给 captive DNS 的 socket 留余量。

## 配置项

热点相关配置在 `components/net/Kconfig.projbuild`：
`AGENT_AP_SSID` / `AGENT_AP_PASSWORD` / `AGENT_AP_IP`。

## 已知限制

- **登录门禁覆盖除配网页之外的一切**，但**配网页免登录** ——
  设备没连外网时，任何能连上热点的人都能改 WiFi 配置。
- **忘了管理口令只能重新烧固件**（会连带清掉 NVS 里的口令）；恢复出厂口令的入口以后再做。
- **模型 API Key 走 HTTP 明文提交**（局域网内），设备侧存 NVS；页面只回显末尾几位。
  同一个局域网的人抓到请求就能拿到 Key —— 要拿到这个请求得先过登录门禁。
- **接口地址与模型名也能在设置页改**（存 NVS，缺省用固件里的 Kconfig 值）——
  换账号体系（国内站 / 国际站）或换模型不用重新烧固件。
  页面上的「模型厂家」下拉只是**帮你把端点和模型名填好**，两个框填完照样能手改；
  **厂家本身不存进设备**，设备只认端点与模型名，页面靠端点的域名反查是哪一家。
  但**换域名要重钉 TLS 信任锚**（不同域名的证书链不同），那个仍然要改代码 ——
  固件目前钉了 MiniMax / DeepSeek / 智谱 GLM / Kimi / 豆包 / 千问这六家的锚，
  换成清单之外的厂商，握手会因证书验不过而失败。
- 聊天历史只在设备内存里，刷新页面就没了（浏览器侧不缓存对话）。
- **MiniMax 账户余额不足时，聊天框会显示「MiniMax 账户余额不足，请在
  platform.minimax.cn 充值（1008）」** —— 这是账户问题，不是固件问题。
- 任务页只能看和删，**新建任务只能在会话里说**（模型调 `create_task` 工具）——
  这是有意为之：任务的参数要过一遍设备端的判定，网页直接建就绕过那道闸门了。
- 任务页不做「执行历史」，只显示当前状态（待执行/运行中/已完成/失败/已暂停）。
- 配网页只支持「连接路由器」，没有参考项目那种「仅本地使用（不联网）」模式 ——
  本项目没有本地模式业务，后端也没这条支撑。
- 扫描期间手机可能短暂掉线（单射频的固有限制，参考项目同样如此）。
- **依赖 WiFi 能起来**：本板 `esp_wifi_start()` 的射频校准有瞬时电流尖峰会触发棕断复位，
  已用 `CONFIG_ESP_PHY_RF_CAL_NONE=y` 跳过（详见 `memory/gotchas.md` 2026-11-21 那条）。
