"""Render GitHub Release notes from release-manifest.json and SHA256SUMS.txt."""

import argparse
import json
from pathlib import Path


def _lead_paragraph(is_prerelease: bool) -> str:
    if is_prerelease:
        return (
            "面向 **SF32LB57-DevKit-EPD**（SF32LB57GYD7N6 / E0470A03 684×1216 墨水屏）的"
            "候选预览版，包含完整平台固件、ACPU 计算固件与 8 个官方预装应用，"
            "供实机测试与反馈。"
        )
    return (
        "面向 **SF32LB57-DevKit-EPD**（SF32LB57GYD7N6 / E0470A03 684×1216 墨水屏）的"
        "正式发布版本，包含完整平台固件、ACPU 计算固件与 8 个官方预装应用。"
    )


def render_notes(manifest: dict, sha256sums_text: str = '', custom_body: str = '') -> str:
    version = manifest['version']
    tag = manifest['tag']
    version_code = manifest['version_code']
    is_prerelease = bool(manifest.get('is_prerelease', False))
    board = manifest['board']
    build_id = manifest['build_id']
    platform_commit = manifest.get('platform_commit', '')[:12]
    sdk_commit = manifest.get('sdk_commit', '')[:12]
    fw_zip = manifest['firmware_zip']
    sdk_zip = manifest['sdk_zip']

    if custom_body.strip():
        body = custom_body.strip()
    else:
        body = f"""{_lead_paragraph(is_prerelease)}

### 系统平台
- **显示与字体**：E0470A03 墨水屏多模式局部/全局刷新与抖动渲染；系统与阅读字体采用按需解码与多级缓存，支持 TF 卡导入自定义阅读字体（TTF）。
- **动态应用与双核架构**：支持 `.sap` 动态应用包安装、卸载、内部 Flash / TF 卡卷切换及内存隔离回收；主控 HCPU 与 ACPU 协处理器协同处理书籍解析与页面排版渲染。
- **连接与传输**：支持 Wi-Fi（AIC8800D40N）、蓝牙 PAN 网络共享与蓝牙 HID 翻页/控制；内置局域网与 AP 热点 Web 门户，支持文件浏览上传与 `.sap` 应用推送；支持 USB 读卡器模式直接访问 TF 卡。
- **系统服务**：内置前光色温与亮度无级调节、熄屏壁纸与锁屏、闹钟/日程提醒、中英文界面切换、输入法与通用 AI / 语音服务配置。

### 预装应用（8 个）
- **阅读（Books）**：支持 TXT / EPUB / PDF 等常见格式，提供章节目录、字号/行距/字体调节、书签进度保存与后台预排版。
- **笔记（Notes）**：支持新建与编辑文字笔记、语音转写录入与 AI 摘要整理。
- **音乐（Music）**：支持本地音频扫描播放、播放队列、进度记录与扬声器单声道混音输出。
- **图库（Gallery）**：支持 TF 卡图片浏览、灰阶抖动适配与一键设为锁屏壁纸。
- **日历（Calendar）**：支持月历视图、农历与节气显示、日程提醒及桌面小组件。
- **天气（Weather）**：支持多城市天气查询、实况与多日预报及桌面小组件。
- **AI 演示（AI Demo）**：提供流式对话与语音交互示例。
- **应用管理（Store）**：用于管理本地与外部 `.sap` 应用安装及更新。

### 低功耗与开发支持
- **深度休眠优化**：停页静置时整机自动进入 DeepSleep，并联动触摸 IC（FT5446U）中断唤醒、PSRAM Half-Sleep 与外部 NOR Flash Deep Power-Down。
- **TF 卡两段式节能**：空闲时自动停钟，持续静置 20 秒后静默断电且不卸载文件系统，后续读卡时在后台自动快速重初始化恢复访问。
- **烧录与开发包**：固件包内置 `sftool` 全量烧录与保留数据升级两套配置，并同步提供与当前 `build_id` 匹配的便携式 `epd-app-sdk` 供外部开发者构建 `.sap` 应用。

### 附件说明
- `{fw_zip}`：完整烧录包（含 `ftab`、`bootloader`、`main`、`acpu`、`dfu`、`wave_table` 与含 8 个预装应用的 `fs_root.bin`）。解压后使用 `sftool` 配合 `sftool_param.json` 全量烧录，或使用 `sftool_param_preserve_data.json` 保留已有用户分区。
- `{sdk_zip}`：与当前固件 ABI（`build_id`）严格匹配的便携式应用开发包，含公开头文件、固件导出符号表（`exports.json`）、模板工程与 `epd_dev.py` 工具。
- `release-manifest.json` / `SHA256SUMS.txt`：各分区镜像尺寸、校验值与构建元数据。

### 注意事项
- **首次刷入 `{tag}` 请使用 `sftool` 配合 `sftool_param.json` 执行全量烧录**，确保分区表、`ftab`、`dfu` 与预装应用同步更新。
- 刷机前请提前备份设备内部存储与 TF 卡中的个人数据。
- AI、语音与天气功能需在设备设置或配置文件中填入对应服务密钥后使用。
- 反馈问题时请附上「设置 → 关于」中显示的版本号（`{version}`）及复现步骤。"""

    meta_block = f"""

### 构建信息
- 版本：`{version}`（`version_code`: `{version_code}`）
- 目标板：`{board}`
- `build_id`：`{build_id}`
- 平台提交：`{platform_commit}`
- `SiFli-SDK` 提交：`{sdk_commit}`"""

    sums = sha256sums_text.strip()
    if sums:
        meta_block += f"\n\n```text\n{sums}\n```"
    return body + meta_block + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--manifest', type=Path, required=True)
    parser.add_argument('--sha256sums', type=Path)
    parser.add_argument('--notes-file', type=Path,
                        help='Optional custom release notes markdown body overriding the default template')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()

    manifest = json.loads(args.manifest.read_text(encoding='utf-8'))
    sums_text = args.sha256sums.read_text(encoding='utf-8') if args.sha256sums and args.sha256sums.is_file() else ''
    custom = args.notes_file.read_text(encoding='utf-8') if args.notes_file and args.notes_file.is_file() else ''
    notes = render_notes(manifest, sha256sums_text=sums_text, custom_body=custom)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(notes, encoding='utf-8')


if __name__ == '__main__':
    main()
