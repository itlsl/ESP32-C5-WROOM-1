# 文档素材目录（docs）

这里放 README 用到的图片、截图、架构图和视频，随仓库提交，方便开源到 GitHub。
空目录用 `.gitkeep` 占位，放入文件后可删掉 `.gitkeep`。

## 目录结构

```
agent_terminal/
├── README.md
└── docs/
    ├── README.md                 本说明（命名 + 插入写法）
    └── assets/
        ├── screenshots/          圆形屏照片、Web 界面截图
        │   ├── dashboard.png     圆形屏仪表盘实拍
        │   └── web-console.png   Web 控制台会话页
        ├── diagrams/             架构图、流程图
        ├── hardware/             整产品图、电路板、接线图
        ├── gifs/                 README 内嵌短动图（可选）
        ├── videos/               完整演示视频
        └── demo-poster.jpg       视频封面（放 assets 根下即可）
```

## 文件命名

英文小写 + 短横线，见名知意：

| 目录 | 命名示例 |
|---|---|
| `assets/screenshots/` | `dashboard.png`、`web-console.png`、`web-tasks.png`、`web-settings.png` |
| `assets/diagrams/` | `architecture.png`、`chat-flow.png`、`task-flow.png` |
| `assets/hardware/` | `board-front.jpg`、`pcb-top.jpg`、`pinout.png` |
| `assets/gifs/` | `demo.gif` |
| `assets/videos/` | `demo.mp4` |

## 在 README.md 里插入图片

从 `agent_terminal/README.md` 出发，路径以 `docs/assets/` 开头：

```markdown
![圆形屏仪表盘](docs/assets/screenshots/dashboard.png)
![Web 控制台会话页](docs/assets/screenshots/web-console.png)
```

### 控制显示宽度

```html
<img src="docs/assets/screenshots/web-console.png" alt="Web 控制台会话页" width="360">
```

### 并排多图

```markdown
| 实时页 | 会话页 | 任务页 |
|---|---|---|
| <img src="docs/assets/screenshots/web-live.png" width="240"> | <img src="docs/assets/screenshots/web-console.png" width="240"> | <img src="docs/assets/screenshots/web-tasks.png" width="240"> |
```

## 在 README.md 里插入视频

GitHub 的 Markdown 渲染**不支持** `<video src="docs/assets/videos/demo.mp4">` 这种仓库内相对路径。三种可行做法：

1. **封面图 + 点击跳转（推荐）**
   ```markdown
   [![点击观看完整演示视频](docs/assets/demo-poster.jpg)](docs/assets/videos/demo.mp4)
   ```
2. **短片段转 GIF 直接内嵌**（放 `assets/gifs/`，当普通图片插入）
   ```markdown
   ![演示动图](docs/assets/gifs/demo.gif)
   ```
   ```bash
   ffmpeg -i docs/assets/videos/demo.mp4 -vf "fps=12,scale=640:-1" docs/assets/gifs/demo.gif
   ```
3. **GitHub 网页编辑器拖拽上传 `.mp4`**：会生成可在 README 内播放的 `user-attachments` 链接；或将视频放到 B 站/YouTube 后贴链接。

## 体积建议

| 类型 | 建议 |
|---|---|
| 界面截图 | PNG，宽度 750~1200px，单张 < 1MB |
| 实物照片 | JPG（质量 80~85），长边 ≤ 1600px，单张 < 1MB |
| 架构图 / 流程图 | PNG 或 SVG（保留 drawio / mermaid 源文件） |
| GIF | 宽度 ≤ 640px，时长 5~10 秒，< 5MB |
| 视频 | MP4（H.264），< 50MB（GitHub 单文件上限 100MB） |
