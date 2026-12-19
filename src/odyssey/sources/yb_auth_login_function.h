/*-------------------------------------------------------------------------
 *
 * yb_auth_login_function.h
 * Client login when Postgres does not run YugabyteDB's connection manager
 * protocol in core: conn mgr authenticates the client itself, with what the
 * yb_cm extension's login functions return on a control connection.
 *
 * Copyright (c) YugabyteDB, Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License"); you may not
 * use this file except in compliance with the License.  You may obtain a copy
 * of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS, WITHOUT
 * WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.  See the
 * License for the specific language governing permissions and limitations
 * under the License.
 *
 * IDENTIFICATION
 *	  sources/yb_auth_login_function.h
 *
 *-------------------------------------------------------------------------
 */

#ifndef YB_AUTH_LOGIN_FUNCTION_H
#define YB_AUTH_LOGIN_FUNCTION_H

/* What one login learned from the control connection. */
typedef struct yb_login_reply {
	/* yb_cm.login(): empty until its row arrives */
	char verdict[64];
	/* pg_authid.rolpassword of the role, NULL if it has none */
	char *verifier;

	/* yb_cm.session() */
	bool session_done;
	/* ParameterStatus packets for the client, sent after AuthenticationOk */
	machine_msg_t *param_status;

	/* the first ErrorResponse; code is empty if there was none */
	char error_code[6];
	char *error_message;
} yb_login_reply_t;

extern int yb_auth_frontend_login_function(od_client_t *client);

#endif /* YB_AUTH_LOGIN_FUNCTION_H */
