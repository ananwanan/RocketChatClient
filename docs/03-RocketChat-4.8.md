# Rocket.Chat 4.8 接口变更与排障

2026-12-24 · 本次实现使用 4.8.0 标签核对协议。具体部署的补丁、权限和代理设置可能造成差异。下列 REST 路径均相对于服务器根地址下的 `/api/v1`。

群聊接口按 Rocket.Chat 4.8.0 的 [私有分组](https://github.com/RocketChat/Rocket.Chat/blob/4.8.0/apps/meteor/app/api/server/v1/groups.js)、[公开频道](https://github.com/RocketChat/Rocket.Chat/blob/4.8.0/apps/meteor/app/api/server/v1/channels.js)、[频道移除成员](https://github.com/RocketChat/Rocket.Chat/blob/4.8.0/apps/meteor/app/api/server/v1/channels.ts) 和 [私聊](https://github.com/RocketChat/Rocket.Chat/blob/4.8.0/apps/meteor/app/api/server/v1/im.ts) 路由设计。部署环境的实际权限和响应尚未联调。

## 与 M2 的差异

| 业务 | 4.8 实现 |
|---|---|
| 会话列表 | `GET subscriptions.get` 和 `GET rooms.get` 的 `update` 数组按订阅 `rid` 和房间 `_id` 合并。使用订阅 `t`、`name`、`fname`、`unread`、`alert`，隐藏已关闭的订阅。不将订阅 `_id` 当作房间 ID |
| 私聊 | `POST im.create` 传入 `username`。普通私聊和多人私聊使用 `im.history`。成员名由订阅优先提供。旧的三列表接口保留为兼容回退 |
| 新建群聊 | 私有分组和公开频道分别调用 `POST groups.create`、`channels.create`，传 `name` 和登录名数组 `members`。多人私聊调用 `POST im.create`，传逗号分隔的 `usernames`。返回对象分别取 `group`、`channel`、`room` |
| 群资料与成员 | 按类型调用 `GET groups.info` 或 `channels.info`，使用 `roomId` 核对房间，读取主题、公告、简介、创建者与人数。标题优先使用房间 `usersCount`，成员页用未筛选的 `total` 校正人数。成员列表复用下方提及接口，按 50 条分页。多人私聊仅查询成员及会话基本信息 |
| 群公告 | 公开频道调用 [`POST channels.setAnnouncement`](https://github.com/RocketChat/Rocket.Chat/blob/4.8.0/apps/meteor/app/api/server/v1/channels.ts)，私有分组调用 [`POST groups.setAnnouncement`](https://github.com/RocketChat/Rocket.Chat/blob/4.8.0/apps/meteor/app/api/server/v1/groups.js)。传 `roomId` 和 `announcement`，空字符串清除公告，`topic` 独立。仅 HTTP 2xx 且 `success: true` 时更新本机显示 |
| 公告编辑权限 | 从 `me.roles` 读取 `admin`，从当前账号对应房间的 `subscriptions.get` 记录读取 `owner` 或 `moderator`。创建者用群资料的 `u._id` 核对，缺失时回退到 `u.username`。上述身份可在未归档群打开编辑框。服务器按 [`edit-room` 权限](https://github.com/RocketChat/Rocket.Chat/blob/4.8.0/apps/meteor/app/channel-settings/server/methods/saveRoomSettings.js)判断是否允许写入 |
| 用户目录 | 添加成员窗口的“所有成员”分组调用 `GET users.list`，每页 `count=50`，按 `username`、`_id` 排序；仅请求 `_id`、`username`、`name`、`avatarUrl`、`status`。原始条数推进 offset，排除无法用于邀请的缺少 ID / 登录名条目。遵守服务端返回范围，读取失败可重试；不会把本机联系人冒充完整目录。4.8 端点约定见 [上游源码](https://github.com/RocketChat/Rocket.Chat/blob/4.8.0/apps/meteor/app/api/server/v1/users.js)。 |
| 成员变更 | 双栏添加窗口从单人私聊获取候选，搜索其他用户或候选缺少 ID 时用 `users.info` 将完整用户名解析为用户 ID；先分页核对当前群成员，再对勾选用户逐一提交。私有分组用 `POST groups.invite`、`groups.kick`，公开频道用 `channels.invite`、`channels.kick`，均传 `roomId` 和 `userId`。权限由服务器判定，成功后重新读取成员 |
| 公开目录 | `GET channels.list` 根据 `offset`、`count` 和 `total` 分页。未加入的频道是否能预览由服务器决定 |
| 历史记录 | 根据 `c/p/d` 分别调用 `channels.history`、`groups.history`、`im.history`。传 `inclusive=true`、`showThreadMessages=true`，时间边界为带毫秒的 UTC ISO 8601。以最早时间及同一毫秒已加载数量为上翻游标 |
| 增量同步 | `GET chat.syncMessages` 传 `roomId`、`lastUpdate`。合并 `result.updated` 和 `result.deleted`。使用 HTTP Date 并保留重叠区间，按消息 ID 去重，按 `_updatedAt` 过滤旧版本。接口不可用时按 `oldest` 补拉历史 |
| 发送 | `POST chat.postMessage` 使用 `roomId` 和 `text`。不自动重放网络超时后的发送操作。401 重登同批只执行一次 |
| 提及 | 按会话类型调用 `GET channels.members`、`groups.members`、`im.members`，传 `roomId`、`offset`、`count` 和可选的 `filter`。选择后写入 `@username`。显示时优先复用消息里的姓名及已知发言人，未识别的用户名异步调用 `users.info?username=…`，未找到时保留原文。首屏请求失败时改列已加载的发言人 |
| 接收提及 | 优先匹配 `mentions[]._id`，缺少 ID 时比较登录名。没有有效提及条目时按正文中的完整 `@username` 匹配，排除代码、引文和邮箱等常见误报。未读标记取订阅的 `userMentions`，不把全员提及计为个人提及 |
| 引用 | 发送形如 `[ ](站点/channel/频道名?msg=消息ID)` 的前缀，私有群与私聊分别使用 group、direct。解析引用附件的 message_link、text、image_url 和嵌套图片，缺失时按当前会话已加载的消息 ID 补充预览。仅隐藏引用前缀，其余链接保留 |
| 线程回复 | `POST chat.sendMessage` 的 `message` 含 `rid`、`msg`、`tmid`、`tshow`。回复子消息时定位到根消息。父消息已加载时显示预览 |
| 编辑和删除 | `POST chat.update` 传 `roomId/msgId/text`。删除为 `POST chat.delete`，传 `roomId/msgId` |
| 已读 | `POST subscriptions.read` 使用 `rid`。只在当前会话、窗口前台、位于底部且不在搜索状态时请求 |
| 附件列表 | 按房间类型调用 `channels.files`、`groups.files` 或 `im.files`，传 roomId、count、offset 和 sort。只使用当前房间记录的文件 ID 和编码后的文件名构造本站上传路径。文件 ID 不参与回复、编辑或删除 |
| 历史导出 | 从当前账号的本地 SQLite 读取全部会话的有效缓存，不发起 history 请求。导出范围受已加载历史、订阅清理和缓存配额限制 |
| 文件 | `POST rooms.upload/{rid}`，multipart 用 `file` 上传文件，可选的 `msg` 携带图片正文。4.8 直接创建并返回 `message`，不再二次发送。接收时保留与正文不同的附件 `description` 和 `text`，引用附件的 `message_link` 单独处理。见 [4.8 上传路由](https://github.com/RocketChat/Rocket.Chat/blob/4.8.0/apps/meteor/app/api/server/v1/rooms.js#L73-L115)和[文件消息构造](https://github.com/RocketChat/Rocket.Chat/blob/4.8.0/apps/meteor/app/file-upload/server/methods/sendFileMessage.ts) |
| 个人信息 | `GET me` 读取 `status` 和 `statusText`。`POST users.setStatus` 发送 `status`、`message`，签名使用自定义状态文字。`POST users.setAvatar` 通过 multipart 字段 `image` 单独上传头像。头像上传失败后可保留已保存的状态并重试 |
| 头像与在线状态 | `GET users.info` 按用户 ID 或登录名查询。访问同站 `/avatar/{username}?format=png&size=68`，ImageCodec 在后台生成 34×34 缩略图，缓存失败则显示首字母 |
| 本地搜索 | 通过 SQLite 查已缓存的会话内容，留空关键词可按时间翻页，搜索词不发送给服务器。完整说明见 [本地缓存](05-离线依赖与消息缓存.md) |
| 在线搜索 | `GET chat.search` 传 `roomId/searchText/count/offset`。搜索结果与实时会话分开维护 |
| 搜索上下文 / 引用定位 | `GET chat.getMessage?msgId=…` 核对原消息 ID、房间、可见性和时间，再调用当前房间的 `channels.messages` / `groups.messages` / `im.messages`。通过 EJSON `query` 传 `ts.$lte/$gte` 与毫秒 `$date`，`sort.ts` 分别为 -1 / 1，每侧默认最多 20 条、上限 100，排除锚点 ID 以及隐藏、撤回、加密消息。三次请求任一次失败整体失败，不显示部分上下文；当前 UI 仅定位当前会话中的原消息 |
| 推送 | 服务器根地址加 `/websocket`。WinHTTP 升级，DDP 1 握手，调用 `login` 的 `resume` 参数复用 REST 令牌。订阅 `stream-room-messages`、`stream-notify-room` 的 `deleteMessage` 及 `stream-notify-user` 的 `rooms-changed/subscriptions-changed/notification` |
| 容错 | 处理 DDP 的 `ready`、`changed`、`added`、`ping/pong`、EJSON 日期和分片。切换频道退订旧房间。断开后从 1 秒指数退避到 60 秒，重连后补拉增量。令牌变化会重新认证 |

上下文协议核对 Rocket.Chat 4.8.0 的 [单条消息鉴权](https://github.com/RocketChat/Rocket.Chat/blob/4.8.0/apps/meteor/app/lib/server/methods/getSingleMessage.ts)、[公开频道消息](https://github.com/RocketChat/Rocket.Chat/blob/4.8.0/apps/meteor/app/api/server/v1/channels.ts)、[私有群消息](https://github.com/RocketChat/Rocket.Chat/blob/4.8.0/apps/meteor/app/api/server/v1/groups.js)、[私聊消息](https://github.com/RocketChat/Rocket.Chat/blob/4.8.0/apps/meteor/app/api/server/v1/im.ts) 和 [EJSON 查询解析](https://github.com/RocketChat/Rocket.Chat/blob/4.8.0/apps/meteor/app/api/server/helpers/parseJsonQuery.ts)。`history` 固定倒序，不能仅传 `oldest` 代替取最近后文。`im.messages` 只使用 `sort.ts`，同毫秒的服务端顺序不作保证；客户端单独保留锚点，再按 `(ts, id)` 排序去重。

上下文使用独立显示缓冲，不向主 `MessagePager` 合并中间片段，不修改同步时间游标或已读位置。异步请求按房间与请求序号隔离；已知编辑版本和删除标记保留至切房或撤销访问权限，搜索页和上下文响应显示及入缓存前统一协调，返回后重新打开上下文也保留保护。上下文发现的较新版本仅修订来源列表中已有消息，窗口外新消息继续由普通会话同步处理。结果可写入当前账号允许的本地缓存，但保持主历史连续分页不变。

## 通知与附件

托盘切换状态先读取 `me`，再通过 `users.setStatus` 携带原有签名提交。在线和“Q我吧”映射到 `online`，离开映射到 `away`，忙碌和请勿打扰映射到 `busy`，隐身映射到 `offline`。“离线”走注销流程。

订阅携带 ls 时记录该账号的已读时间。当前会话在前台且滚至末尾时也记录所见消息的服务端时间和 ID。迟到的旧消息不会重新触发提醒，新消息继续走正常过滤。每个会话最多保留一条活动 Toast，托盘气泡使用实时模式。

实时通知从 `payload.sender` 和 `payload.message` 读取发送者、消息及提及信息。外层发送者 ID 优先，沿用内层用户名时必须核对 ID。头像沿用异步下载和本机缓存。只有用户 ID 时，通过 `users.info?userId=…` 异步取得用户名，核对 ID 后再取头像。直接提及可在普通消息的合并窗口内单独提醒一次，连续提及仍会合并。隐藏通知内容时标题、正文均保持通用文案。会话读取消除未读角标，历史消息头的“@ 你”标记保留。

主动预览和另存为只统计 HTTP 200 响应体的读取字节。提供可靠的 `Content-Length` 时显示总大小和百分比，未知长度时显示已读字节。保存成功以临时文件写入及替换完成为准。自动获取缩略图和头像不占用下载状态栏。

桌面通知、仅私聊和显示内容开关按账号保存，开启通知仍遵循联系人和会话免打扰。当前会话的新消息、其他会话的 DDP 通知和离线补拉的未读变化共用提醒逻辑。使用消息 ID 去重，同一房间 1.5 秒内合并提醒。用户忙碌、已在前台看到当前会话末尾或命中免打扰设置时不弹窗。配置联系人免打扰后，若服务器未提供发送者且无法由私聊对象确认身份，该条提醒也会被抑制。偏好仅影响本机。

`soundEnabled` 和 `flashEnabled` 分别控制通知声音与托盘头像闪动，旧配置默认开启。托盘与弹窗共用消息去重和过滤，弹窗合并期间仍可更新托盘发送者。托盘点击先定位最新会话，保留其他会话的提醒。接收推送后先等订阅报告未读，再根据未读归零清除提醒，以免过期快照提前结束闪动。关闭预览或临时锁定客户端时，新通知使用通用文案和消息图标。

图片与视频通过当前站点的 `/file-upload/` 路径下载，客户端限制单个文件为 64 MiB。图片通过 [ImageCodec](05-离线依赖与消息缓存.md) 读取首帧并按比例缩放，常规 PNG 使用 LodePNG，其他格式或大图使用 WIC。视频将内存字节流交给 [Media Foundation 播放器](https://learn.microsoft.com/en-us/windows/win32/api/mfmediaengine/nf-mfmediaengine-imfmediaengineex-setsourcefrombytestream)。正文中的外部 HTTP 或 HTTPS 地址需要用户确认才会交给浏览器。

## 为什么 im.list 可能为空

在 4.8.0 的 [im.ts](https://github.com/RocketChat/Rocket.Chat/blob/4.8.0/apps/meteor/app/api/server/v1/im.ts) 中，取订阅使用 `t`，后续查询房间时却写为 `type`。这能解释部分部署的空列表，无法据此断定某台内网服务器的实际原因。该版本的 `dm.list` 与 `im.list` 共用实现。只更改别名未必有效。

1. 用当前账号的认证头检查 `subscriptions.get` 返回的 `update` 中是否存在 `t == "d"`，查看 `rid` 和 `open`。
2. 用该 `rid` 匹配 `rooms.get` 中的 `_id`，再以相同值查询 `im.history?roomId=...`。不要使用订阅自身的 `_id`。
3. 已隐藏的私聊可以通过输入准确用户名再点“新私聊”重新打开。如果订阅也不存在，应核对当前登录账户、站点、订阅及访问权限。无需使用管理员的全站私聊接口。

## 退出、解散与关闭会话

| 操作 | 4.8 接口 | 客户端行为 |
|---|---|---|
| 退出公开频道或私有群 | `POST rooms.leave`，`{roomId}` | 普通已订阅成员可发起；最后一位群主需先转让角色，权限或归档限制以服务器响应为准 |
| 解散公开频道 / 私有群 | `POST channels.delete` / `groups.delete`，`{roomId}` | 管理员、群主/群管理员或已确认的创建者显示入口；确认后请求，服务器最终校验删除权限 |
| 解散多人私聊 | `POST im.delete`，`{roomId}` | 工作区管理员可发起，服务器最终校验 `delete-d` 等权限 |
| 关闭多人私聊 | `POST im.close`，`{roomId}` | 明确标注仅隐藏会话，成员身份不变，收到新消息可能重新显示 |

Rocket.Chat 4.8.7 的 [DirectMessageRoomType](https://github.com/RocketChat/Rocket.Chat/blob/4.8.7/apps/meteor/server/lib/rooms/roomTypes/direct.ts) 不允许 `LEAVE` 成员操作，[leaveRoom](https://github.com/RocketChat/Rocket.Chat/blob/4.8.7/apps/meteor/app/lib/server/methods/leaveRoom.ts) 会拒绝退出多人私聊。因此不把关闭会话当作退出，也不调用 5.4 才新增的通用 `rooms.delete`。类型专用删除和关闭接口见 [im.ts](https://github.com/RocketChat/Rocket.Chat/blob/4.8.7/apps/meteor/app/api/server/v1/im.ts)。

所有请求均异步执行；失败时显示服务端错误并保留会话。成功后退出当前视图、清除该房间的本地消息缓存与提醒，并使此前的会话列表快照失效，避免迟到回调重新打开已离开的房间。清屏是纯显示操作，不使用这些接口。

## 常见现象

- REST 可用但一直提示轮询。检查代理能否将 `/websocket` 升级到 HTTP 101，确认 TLS 证书和子路径匹配，空闲超时大于心跳周期。
- 频道预览或文件上传被拒绝。检查成员资格、只读设置、服务器大小和 MIME 类型限制、反向代理上传上限。在线搜索为空时检查服务端索引与搜索权限。本地搜索只覆盖已缓存的内容。
- HTTP 429 表示请求过于频繁。可增大本地配置的轮询间隔，尤其是多人共享出口时。
- 没有 Toast。检查 Windows 通知设置、专注模式和开始菜单快捷方式。同时检查忙碌状态和会话、联系人免打扰设置。
- 登录页收到 HTML 或重定向。请直接填写最终服务器根地址，确保代理没有将 API 转向浏览器认证页面。网络层禁止携带凭据跟随重定向。

## 代码参考

- 4.8.0 服务端 [订阅](https://github.com/RocketChat/Rocket.Chat/blob/4.8.0/apps/meteor/app/api/server/v1/subscriptions.js)、[房间与上传](https://github.com/RocketChat/Rocket.Chat/blob/4.8.0/apps/meteor/app/api/server/v1/rooms.js)、[消息](https://github.com/RocketChat/Rocket.Chat/blob/4.8.0/apps/meteor/app/api/server/v1/chat.js)、[历史](https://github.com/RocketChat/Rocket.Chat/blob/4.8.0/apps/meteor/app/lib/server/methods/getChannelHistory.ts)、[线程](https://github.com/RocketChat/Rocket.Chat/blob/4.8.0/apps/meteor/app/lib/server/methods/sendMessage.js)。
- 4.8.0 的 [个人设置与头像](https://github.com/RocketChat/Rocket.Chat/blob/4.8.0/apps/meteor/app/api/server/v1/users.js)、[公开频道](https://github.com/RocketChat/Rocket.Chat/blob/4.8.0/apps/meteor/app/api/server/v1/channels.js)、[私有分组](https://github.com/RocketChat/Rocket.Chat/blob/4.8.0/apps/meteor/app/api/server/v1/groups.js)、[多人私聊](https://github.com/RocketChat/Rocket.Chat/blob/4.8.0/apps/meteor/app/api/server/v1/im.ts) 和 [桌面通知](https://github.com/RocketChat/Rocket.Chat/blob/4.8.0/apps/meteor/app/lib/server/functions/notifications/desktop.js)。
- [DDP 房间订阅](https://developer.rocket.chat/apidocs/stream-room-messages-realtime) 与 [用户通知](https://developer.rocket.chat/apidocs/notify-user-realtime)。
- 客户端入口位于 `core/api/RocketChatClientApi.cpp`、`core/ddp/DdpClient.cpp`、`core/net/MediaQueue.cpp`、`ui/MainDlg.cpp` 和 `ui/MainSync.cpp`。
