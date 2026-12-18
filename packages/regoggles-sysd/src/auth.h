/* auth.c — regoggles.auth: shadow-backed login, sessions, role policy. */
#pragma once
int auth_register(struct ubus_context *c);
/* drop every paired-device token (bt.devices.forget); returns how many */
int auth_paired_tokens_revoke(void);
