# reGoggles MCP 服务

[English](README.md) | 简体中文

让大模型（Claude Code、Claude Desktop 或任何支持 MCP 的客户端）直接调用眼镜的能力：查状态、看温度、拍照、录像、取文件。
服务跑在**电脑上**，走眼镜的 HTTP 接口（和两个控制台、Python SDK 同一条路），眼镜侧不需要任何改动。

- 工具清单在启动时从眼镜的 `api.manifest` 生成：**一个方法一个工具**，名字是方法名把点换成下划线（`camera.photo.capture` → `camera_photo_capture`），参数和类型来自清单，说明来自本服务里的一张表。
- **按角色过滤**：每个方法都问一遍眼镜 `auth.check`，这个账号（密码登录的 root / 其它用户，或令牌文件里的 agent 令牌）不被允许的方法不出现在工具清单里。
- **账号类方法不暴露**（`auth.*`：登录由服务自己完成，改密码、配对令牌、SSH 密钥不交给模型）；`bt.events` 只在蓝牙管道上有效，也不暴露。
- 会重启、擦数据、装固件、关链路的方法标成破坏性：**默认只回复"将要做什么"，不执行**；启动时加 `--allow-destructive` 才真执行（客户端仍会按标注向用户确认）。只读方法标了 `readOnlyHint`。
- `camera_photo_capture` 把照片直接作为图片内容返回；另加一个 `files_download`，把会话里的文件（MP4、WAV、rgimu、照片）存到电脑上。

## 运行

需要 [uv](https://docs.astral.sh/uv/)（依赖写在脚本头部，第一次运行自动装 `mcp`）。眼镜要能从这台电脑访问到，并且**启动时就在线**。

```sh
REGOGGLES_HOST=<board-ip> REGOGGLES_PW=<密码> \
    uv run integrations/mcp/regoggles_mcp.py
```

| 环境变量 | 意思 |
|---|---|
| `REGOGGLES_HOST` | 眼镜的地址（必填）。端口默认 80，`REGOGGLES_PORT` 可改 |
| `REGOGGLES_PW` | 登录密码；或者 `REGOGGLES_PW_FILE` 指向一个只有一行密码的文件（缺省找 `~/.regoggles_pw`，权限 600）。用户名默认 root，`REGOGGLES_USER` 可改 |
| `REGOGGLES_TOKEN` | 不用密码、直接用一个长期令牌（眼镜 `/etc/regogglesd/tokens` 里的一行，角色随令牌）。给了它就忽略密码 |

登录拿到的 token 12 小时有效，过期后服务用密码自动重登并重试一次；服务退出时注销会话。

| 选项 | 作用 |
|---|---|
| `--objects camera,sys` | 只暴露这些方法前缀（camera、sys、sensor、wifi、io、tof……）。缺省全部，root 账号下是 130 多个工具，嫌多就收窄 |
| `--allow-destructive` | 破坏性方法真执行 |
| `--dry-run` | 每次调用只回复"将要调用什么"，什么都不发（用来看模型会做什么） |
| `--no-images` | 拍照只回复描述，不取图 |
| `--max-result-kb 256` | 单次回复的上限，超过截断（`REGOGGLES_MCP_MAX_RESULT_KB`） |

服务只往 stderr 写日志（启动时一行：型号、序列号、固件、身份、工具数）。

## 客户端配置

Claude Code：

```sh
claude mcp add regoggles -e REGOGGLES_HOST=<board-ip> -e REGOGGLES_PW=<密码> \
    -- uv run <仓库路径>/integrations/mcp/regoggles_mcp.py
```

Claude Desktop / 其它用 JSON 配置的客户端（`claude_desktop_config.json`）：

```json
{
  "mcpServers": {
    "regoggles": {
      "command": "uv",
      "args": ["run", "<仓库路径>/integrations/mcp/regoggles_mcp.py"],
      "env": {
        "REGOGGLES_HOST": "<board-ip>",
        "REGOGGLES_PW_FILE": "/home/<user>/.regoggles_pw"
      }
    }
  }
}
```

想先手动点一遍工具，用 [MCP Inspector](https://github.com/modelcontextprotocol/inspector)：

```sh
REGOGGLES_HOST=<board-ip> REGOGGLES_PW=<密码> \
    npx @modelcontextprotocol/inspector uv run integrations/mcp/regoggles_mcp.py
```

## 模型看到的规则

服务带一段说明（instructions）告诉模型：结果是眼镜自己的 JSON；`capture_start` 是立即受理，要轮询 `capture_status` 到 `closed`；`files_list` 列会话、`files_download` 取文件；404 是模组不在位、409 是忙（已在录、温控 3 级）、501 是这台不支持；先看 `sys_thermal` / `sys_temp` 判断烫不烫。

眼镜拒绝的调用（参数不对、状态不对）作为工具错误返回，带眼镜的原话和 HTTP 状态码。

## 测试

`test_mcp.py` 对着真实眼镜跑：工具清单（数量、账号方法不在、只读 / 破坏性标注、参数类型）、`sys_info`、`camera_list`、破坏性方法只回复计划、设备的 404 作为错误返回、拍照回图（全分辨率）、`files_download` 落盘、`log_tail`、`--objects` 收窄、`--dry-run`、`--allow-destructive` 真执行（删掉测试照片的会话）、`--no-images`、眼镜仍在。会拍两张照片并删除它们的会话。

```sh
REGOGGLES_HOST=<board-ip> REGOGGLES_PW=<密码> uv run integrations/mcp/test_mcp.py
```

设置 `REGOGGLES_VIEWER_TOKEN=<一个 viewer 角色的令牌>` 时多测一段：viewer 令牌只拿到只读方法（令牌要事先写进眼镜的令牌文件，测完删掉）。

## 没做的

- 不订阅事件：要等一件事完成就轮询状态方法。
- 眼镜不在线时服务起不来（工具清单来自眼镜）。
- 方法说明这张表在服务里手工维护，眼镜新增的方法没有说明时照样暴露（按"写"处理，说明只有方法名）。
