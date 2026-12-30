#pragma once

/*
 * 固件预置 —— 老版 Pi-Star 4.x / J-Star 后台登录凭据 (V0.6.20)
 * ------------------------------------------------------------------
 * 老版 Pi-Star 4.x 与 J-Star 的 /admin 后台走 nginx HTTP Basic Auth,
 * 这两套系统的默认账号/密码固定为 pi-star / raspberry。
 *
 * 本文件把这对凭据【编译期固化】在固件里, 专供 pistar::legacy_request()
 * (老版/J-Star 专用请求) 使用 —— 与设置页的 "Pi-Star 连接设置" 中
 * user/pass 字段【完全解耦】:
 *   · Pi-Star OS   -> 会话登录, 用设置页 user/pass (默认 pi-star/raspberry)
 *   · 老版/J-Star  -> Basic Auth, 用本文件固化的凭据, 不受设置页改动影响
 * 因此即便在设置页为 Pi-Star OS 改了密码, 老版/J-Star 仍能正常认证,
 * 真正做到"写好一次, 以后不用改"。
 *
 * 若某台老版设备被改过默认密码, 只需修改下面两个宏后重新编译烧录。
 * 注意: 这里只影响老版/J-Star; Pi-Star OS 的登录凭据请在设置页修改。
 */

#define LEGACY_PISTAR_USER    "pi-star"
#define LEGACY_PISTAR_PASS    "raspberry"
