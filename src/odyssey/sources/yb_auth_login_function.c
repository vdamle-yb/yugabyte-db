/*-------------------------------------------------------------------------
 *
 * yb_auth_login_function.c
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
 *	  sources/yb_auth_login_function.c
 *
 *-------------------------------------------------------------------------
 */

#include <kiwi.h>
#include <machinarium.h>
#include <odyssey.h>

#define CONTEXT_LOGIN_FUNCTION "login function"

#define YB_TEXTOID 25

static void yb_login_reply_init(yb_login_reply_t *reply)
{
	memset(reply, 0, sizeof(*reply));
}

static void yb_login_reply_free(yb_login_reply_t *reply)
{
	free(reply->verifier);
	free(reply->error_message);
	if (reply->param_status != NULL)
		machine_msg_free(reply->param_status);
	yb_login_reply_init(reply);
}

/* Append Parse, Bind and Execute of one unnamed statement with text arguments. */
static machine_msg_t *yb_login_write_call(machine_msg_t *msg, char *query,
					  int argc, char **argv)
{
	int *types = malloc(sizeof(int) * argc);
	int *lens = malloc(sizeof(int) * argc);
	machine_msg_t *next = NULL;

	if (types == NULL || lens == NULL)
		goto done;
	for (int i = 0; i < argc; i++) {
		types[i] = YB_TEXTOID;
		lens[i] = strlen(argv[i]);
	}

	next = kiwi_fe_write_parse(msg, "", 1, query, strlen(query) + 1, argc,
				   types);
	if (next != NULL)
		next = kiwi_fe_write_bind(next, "", 1, "", 1, 0, NULL, 0, NULL,
					  argc, lens, argv);
	if (next != NULL)
		next = kiwi_fe_write_execute(next, "", 1, 0);

done:
	free(types);
	free(lens);
	if (next == NULL && msg != NULL)
		machine_msg_free(msg);
	return next;
}

/*
 * Send yb_cm.login() and yb_cm.session() for this client in one write, with
 * one Sync. An error in the first makes Postgres skip the second.
 */
static int yb_login_send(od_client_t *client, od_server_t *server)
{
	od_instance_t *instance = client->global->instance;
	kiwi_var_t *settings = client->yb_startup_settings.vars;
	int nsettings = client->yb_startup_settings.size;
	int argc = 0;
	int rc = -1;
	machine_msg_t *msg = NULL;
	char **argv = malloc(sizeof(char *) * (2 + 2 * nsettings));
	/* "select yb_cm.session($1,$2" + ",$n" per option + ")" */
	int query_size = 64 + 8 * 2 * nsettings;
	char *query = malloc(query_size);

	if (argv == NULL || query == NULL)
		goto done;

	argv[argc++] = client->startup.user.value;
	argv[argc++] = client->startup.database.value;

	msg = yb_login_write_call(
		NULL, "select verdict, verifier from yb_cm.login($1, $2)", argc,
		argv);
	if (msg == NULL)
		goto done;

	int len = od_snprintf(query, query_size,
			      "select yb_cm.session($1, $2");
	for (int i = 0; i < nsettings; i++) {
		argv[argc++] = settings[i].name;
		argv[argc++] = settings[i].value;
		len += od_snprintf(query + len, query_size - len, ", $%d, $%d",
				   argc - 1, argc);
	}
	od_snprintf(query + len, query_size - len, ")");

	msg = yb_login_write_call(msg, query, argc, argv);
	if (msg != NULL)
		msg = kiwi_fe_write_sync(msg);
	if (msg == NULL)
		goto done;

	rc = od_write(&server->io, &msg);
	if (rc == -1) {
		od_error(&instance->logger, CONTEXT_LOGIN_FUNCTION, client,
			 server, "write error: %s", od_io_error(&server->io));
		server->offline = 1;
	} else {
		od_server_sync_request(server, 1);
	}

done:
	free(argv);
	free(query);
	return rc;
}

/* yb_cm.login()'s row: verdict, verifier. */
static int yb_login_read_row(yb_login_reply_t *reply, char *data, uint32_t size)
{
	char *pos = data + sizeof(kiwi_header_t);
	uint32_t left = size - sizeof(kiwi_header_t);
	uint16_t ncolumns;
	uint32_t len;

	if (kiwi_read16(&ncolumns, &pos, &left) == -1 || ncolumns != 2)
		return -1;

	if (kiwi_read32(&len, &pos, &left) == -1 || len == UINT32_MAX ||
	    len > left || len >= sizeof(reply->verdict))
		return -1;
	memcpy(reply->verdict, pos, len);
	reply->verdict[len] = '\0';
	pos += len;
	left -= len;

	if (kiwi_read32(&len, &pos, &left) == -1)
		return -1;
	if (len == UINT32_MAX)
		return 0;
	if (len > left)
		return -1;
	reply->verifier = strndup(pos, len);
	return reply->verifier != NULL ? 0 : -1;
}

/*
 * One of yb_cm.session()'s parameters. A reported one becomes a
 * ParameterStatus for the client; one from the client's startup packet is
 * kept to be set on each backend the client uses, see
 * od_frontend_setup_params(). The logical client version is neither.
 */
static int yb_login_read_parameter(od_client_t *client, yb_login_reply_t *reply,
				   char *data, uint32_t size)
{
	char *name;
	uint32_t name_len;
	char *value;
	uint32_t value_len;
	char flags;

	if (kiwi_fe_read_yb_parameter(data, size, &name, &name_len, &value,
				      &value_len, &flags) == -1)
		return -1;

	/*
	 * The version the client starts under, which the auth backend's startup
	 * gives in the other login mode. A control connection's own is from
	 * when that connection started.
	 */
	if (strcmp(name, YB_LOGICAL_CLIENT_VERSION_STR) == 0) {
		char *end;
		long long version;

		errno = 0;
		version = strtoll(value, &end, 10);
		if (errno != 0 || end == value || *end != '\0' || version < 0)
			return -1;
		client->yb_logical_client_version = version;
		yb_od_router_expire_stale_lcv_servers(client->global->router,
						      version);
		return 0;
	}

	if (flags & YB_PARAM_STATUS_REPORT_ENABLED) {
		machine_msg_t *appended = kiwi_be_write_parameter_status(
			reply->param_status, name, name_len, value, value_len);
		if (appended == NULL)
			return -1;
		reply->param_status = appended;
		yb_client_param_status_sent(client, name, name_len, value,
					    value_len);
	}

	if (flags & YB_PARAM_STATUS_SOURCE_STARTUP)
		kiwi_vars_update(&client->yb_vars_startup, name, name_len,
				 value, value_len);
	return 0;
}

/*
 * Runs on a control connection. Leaves the outcome in client->yb_login_reply
 * and returns -1 only if the connection itself failed.
 */
static int yb_login_fetch(od_client_t *client, od_server_t *server)
{
	od_instance_t *instance = client->global->instance;
	yb_login_reply_t *reply = client->yb_login_reply;
	bool login_done = false;
	bool failed = false;

	if (yb_login_send(client, server) == -1)
		return -1;

	/*
	 * Read up to ReadyForQuery whatever happens, so that the connection
	 * goes back to its pool with nothing left to read.
	 */
	for (;;) {
		machine_msg_t *msg = od_read(&server->io, UINT32_MAX);
		if (msg == NULL) {
			od_error(&instance->logger, CONTEXT_LOGIN_FUNCTION,
				 client, server, "read error from server: %s",
				 od_io_error(&server->io));
			server->offline = 1;
			return -1;
		}

		char *data = machine_msg_data(msg);
		uint32_t size = machine_msg_size(msg);
		kiwi_be_type_t type = *data;
		int rc = 0;

		switch (type) {
		case KIWI_BE_READY_FOR_QUERY:
			od_server_sync_reply(server);
			machine_msg_free(msg);
			return failed ? -1 : 0;

		case KIWI_BE_DATA_ROW:
			if (!login_done)
				rc = yb_login_read_row(reply, data, size);
			break;

		case KIWI_BE_COMMAND_COMPLETE:
			if (!login_done)
				login_done = true;
			else
				reply->session_done = true;
			break;

		case YB_OID_DETAILS:
			rc = yb_handle_oid_pkt_client(instance, client, msg);
			break;

		case YB_CONN_MGR_PARAMETER_STATUS:
			/* only yb_cm.session() describes the client's session */
			if (login_done && !reply->session_done)
				rc = yb_login_read_parameter(client, reply,
							     data, size);
			break;

		case KIWI_BE_ERROR_RESPONSE: {
			kiwi_fe_error_t error;

			if (reply->error_code[0] != '\0')
				break;
			if (kiwi_fe_read_error(data, size, &error) == -1 ||
			    error.code == NULL || error.message == NULL) {
				rc = -1;
				break;
			}
			od_snprintf(reply->error_code,
				    sizeof(reply->error_code), "%s",
				    error.code);
			reply->error_message = strdup(error.message);
			break;
		}

		default:
			/* ParseComplete, BindComplete, notices, acks */
			break;
		}

		if (rc == -1) {
			od_error(&instance->logger, CONTEXT_LOGIN_FUNCTION,
				 client, server,
				 "failed to read %s packet from server",
				 kiwi_be_type_to_string(type));
			failed = true;
		}
		machine_msg_free(msg);
	}
}

/* Refuse the login with Postgres's code and wording for this verdict. */
static void yb_login_refuse(od_client_t *client, const char *verdict)
{
	char *user = client->startup.user.value;
	char *database = client->startup.database.value;

	if (strcmp(verdict, "role_not_found") == 0 ||
	    strcmp(verdict, "password_expired") == 0)
		od_frontend_fatal_forward(
			client, KIWI_INVALID_PASSWORD,
			"password authentication failed for user \"%s\"", user);
	else if (strcmp(verdict, "role_cannot_login") == 0)
		od_frontend_fatal_forward(
			client, KIWI_INVALID_AUTHORIZATION_SPECIFICATION,
			"role \"%s\" is not permitted to log in", user);
	else if (strcmp(verdict, "database_not_found") == 0)
		od_frontend_fatal_forward(client, KIWI_UNDEFINED_DATABASE,
					  "database \"%s\" does not exist",
					  database);
	else if (strcmp(verdict, "database_not_accepting_connections") == 0)
		od_frontend_fatal_forward(
			client, KIWI_OBJECT_NOT_IN_PREREQUISITE_STATE,
			"database \"%s\" is not currently accepting connections",
			database);
	else if (strcmp(verdict, "database_permission_denied") == 0)
		od_frontend_fatal_forward(client, KIWI_INSUFFICIENT_PRIVILEGE,
					  "permission denied for database \"%s\"",
					  database);
	else
		od_frontend_fatal(client, KIWI_CONNECTION_FAILURE,
				  "unable to check the login");
}

/* Read the client's next SASL message, within its login timeout. */
static machine_msg_t *yb_login_read_sasl(od_client_t *client)
{
	od_instance_t *instance = client->global->instance;

	for (;;) {
		machine_msg_t *msg = yb_od_read_auth(
			&client->io, yb_od_client_login_time_left_ms(client));

		/* a client cannot hold the login open with other packets */
		if (yb_od_client_login_timed_out(client, msg)) {
			od_error(&instance->logger, CONTEXT_LOGIN_FUNCTION,
				 client, NULL,
				 "timeout reading the password response");
			if (msg != NULL)
				machine_msg_free(msg);
			return NULL;
		}
		if (msg == NULL) {
			od_error(&instance->logger, CONTEXT_LOGIN_FUNCTION,
				 client, NULL, "read error: %s",
				 od_io_error(&client->io));
			return NULL;
		}
		if (*(char *)machine_msg_data(msg) == KIWI_FE_PASSWORD_MESSAGE)
			return msg;
		machine_msg_free(msg);
	}
}

static uint8_t yb_login_mock_key[SCRAM_KEY_LEN];
static pthread_once_t yb_login_mock_key_once = PTHREAD_ONCE_INIT;

static void yb_login_mock_key_init(void)
{
	RAND_bytes(yb_login_mock_key, sizeof(yb_login_mock_key));
}

/*
 * A stand-in for the verifier of a role that has none, so that the exchange
 * looks the same to the client and then fails. The salt is fixed per role
 * name: one that changed between attempts would give the role away.
 */
static int yb_login_mock_verifier(od_scram_state_t *state, char *user)
{
	size_t user_len = strlen(user);
	uint8_t *input = malloc(sizeof(yb_login_mock_key) + user_len);
	uint8_t hash[SCRAM_KEY_LEN];
	const char *errstr = NULL;
	int salt_size = pg_b64_enc_len(SCRAM_DEFAULT_SALT_LEN) + 1;

	if (input == NULL)
		return -1;
	pthread_once(&yb_login_mock_key_once, yb_login_mock_key_init);
	memcpy(input, yb_login_mock_key, sizeof(yb_login_mock_key));
	memcpy(input + sizeof(yb_login_mock_key), user, user_len);
	od_scram_H(input, sizeof(yb_login_mock_key) + user_len, hash, &errstr);
	free(input);
	(void)errstr;

	state->salt = malloc(salt_size);
	if (state->salt == NULL)
		return -1;
	int len = od_b64_encode(hash, SCRAM_DEFAULT_SALT_LEN,
				state->salt, salt_size);
	if (len < 0)
		return -1;
	state->salt[len] = '\0';
	state->iterations = SCRAM_DEFAULT_ITERATIONS;
	RAND_bytes(state->stored_key, sizeof(state->stored_key));
	RAND_bytes(state->server_key, sizeof(state->server_key));
	return 0;
}

/* od_scram_verify_client_proof() reads a whole key from the decoded proof. */
static bool yb_login_proof_is_whole(char *data, size_t size)
{
	const size_t proof_len = pg_b64_enc_len(SCRAM_KEY_LEN);

	return size > proof_len + 3 &&
	       memcmp(data + size - proof_len - 3, ",p=", 3) == 0;
}

/*
 * SCRAM-SHA-256 with the client, against the role's verifier. Returns 0 if
 * the client proved it knows the password, with the server's final message
 * sent; -1 otherwise, with *told set if the client has been sent the reason.
 */
static int yb_login_scram(od_client_t *client, yb_login_reply_t *reply,
			  bool *told)
{
	od_instance_t *instance = client->global->instance;
	od_scram_state_t state;
	machine_msg_t *msg = NULL;
	char *mechanism;
	char *data;
	size_t size;
	char *final_nonce;
	size_t final_nonce_size;
	uint8_t *proof = NULL;
	bool mock = false;
	int rc = -1;

	od_scram_state_init(&state);

	msg = kiwi_be_write_authentication_sasl(NULL, "SCRAM-SHA-256");
	if (msg == NULL || od_write(&client->io, &msg) == -1)
		goto done;

	msg = yb_login_read_sasl(client);
	if (msg == NULL)
		goto done;
	if (kiwi_be_read_authentication_sasl_initial(machine_msg_data(msg),
						     machine_msg_size(msg),
						     &mechanism, &data,
						     &size) == -1 ||
	    strcmp(mechanism, "SCRAM-SHA-256") != 0 ||
	    od_scram_read_client_first_message(&state, data, size) != 0) {
		od_frontend_fatal_forward(client, KIWI_PROTOCOL_VIOLATION,
					  "malformed SCRAM message");
		*told = true;
		goto done;
	}
	machine_msg_free(msg);
	msg = NULL;

	/*
	 * A role that cannot pass still gets the whole exchange, so that the
	 * client cannot tell why it failed.
	 */
	if (strcmp(reply->verdict, "role_not_found") == 0 ||
	    strcmp(reply->verdict, "password_expired") == 0 ||
	    reply->verifier == NULL)
		mock = true;
	else if (strncmp(reply->verifier, "SCRAM-SHA-256$", 14) != 0 ||
		 od_scram_parse_verifier(&state, reply->verifier) == -1) {
		od_error(&instance->logger, CONTEXT_LOGIN_FUNCTION, client,
			 NULL,
			 "user '%s' has a password that is not a SCRAM-SHA-256 verifier",
			 client->startup.user.value);
		mock = true;
	}
	if (mock) {
		if (yb_login_mock_verifier(&state, client->startup.user.value) == -1)
			goto done;
	}

	msg = od_scram_create_server_first_message(&state);
	if (msg == NULL || od_write(&client->io, &msg) == -1)
		goto done;

	msg = yb_login_read_sasl(client);
	if (msg == NULL)
		goto done;
	if (kiwi_be_read_authentication_sasl(machine_msg_data(msg),
					     machine_msg_size(msg), &data,
					     &size) == -1 ||
	    !yb_login_proof_is_whole(data, size) ||
	    od_scram_read_client_final_message(&state, data, size,
					       &final_nonce, &final_nonce_size,
					       &proof) == -1 ||
	    od_scram_verify_final_nonce(&state, final_nonce,
					final_nonce_size) == -1) {
		od_frontend_fatal_forward(client, KIWI_PROTOCOL_VIOLATION,
					  "malformed SCRAM message");
		*told = true;
		goto done;
	}

	if (mock || od_scram_verify_client_proof(&state, proof) != OK_RESPONSE)
		goto done;
	machine_msg_free(msg);

	msg = od_scram_create_server_final_message(&state);
	if (msg == NULL || od_write(&client->io, &msg) == -1)
		goto done;

	rc = 0;

done:
	if (msg != NULL)
		machine_msg_free(msg);
	free(proof);
	od_scram_state_free(&state);
	return rc;
}

/* Check the client's password against the role's verifier. */
static int yb_login_check_password(od_client_t *client, yb_login_reply_t *reply)
{
	od_instance_t *instance = client->global->instance;
	bool told = false;

	if (instance->config.TEST_yb_skip_password_check)
		return 0;

	if (yb_login_scram(client, reply, &told) == 0)
		return 0;

	od_log(&instance->logger, CONTEXT_LOGIN_FUNCTION, client, NULL,
	       "password authentication failed for user '%s' (%s)",
	       client->startup.user.value, reply->verdict);
	if (!told)
		od_frontend_fatal_forward(
			client, KIWI_INVALID_PASSWORD,
			"password authentication failed for user \"%s\"",
			client->startup.user.value);
	return -1;
}

/*
 * Authenticate the client and tell it how its session starts. Returns 0 with
 * AuthenticationOk and the ParameterStatus packets sent, or -1 with the
 * client told why not.
 */
int yb_auth_frontend_login_function(od_client_t *client)
{
	od_instance_t *instance = client->global->instance;
	yb_login_reply_t reply;
	machine_msg_t *msg;
	int rc = -1;

	yb_login_reply_init(&reply);
	client->yb_login_reply = &reply;

	/*
	 * The control connection is given back before the password exchange,
	 * which takes round trips to the client.
	 */
	if (yb_execute_on_control_connection(client, yb_login_fetch) !=
	    OK_RESPONSE) {
		/* the client has been told if no connection could be had */
		od_frontend_fatal(client, KIWI_CONNECTION_FAILURE,
				  "unable to check the login");
		goto done;
	}

	if (reply.verdict[0] == '\0') {
		/* yb_cm.login() itself failed */
		od_error(&instance->logger, CONTEXT_LOGIN_FUNCTION, client,
			 NULL, "yb_cm.login() failed: %s %s", reply.error_code,
			 reply.error_message ? reply.error_message : "");
		od_frontend_fatal(client, KIWI_CONNECTION_FAILURE,
				  "unable to check the login");
		goto done;
	}

	/* the client's pool is found by these, see od_router_route() */
	if (strcmp(reply.verdict, "ok") == 0 &&
	    (client->yb_db_oid < 0 || client->yb_user_oid < 0)) {
		od_error(&instance->logger, CONTEXT_LOGIN_FUNCTION, client,
			 NULL, "yb_cm.login() sent no database or role oid");
		od_frontend_fatal(client, KIWI_CONNECTION_FAILURE,
				  "unable to check the login");
		goto done;
	}

	if (yb_login_check_password(client, &reply) == -1)
		goto done;

	/*
	 * From here on the order is Postgres's: AuthenticationOk, and only then
	 * whatever else keeps this role out of this database, or a bad startup
	 * option. Those are told only to a client that has proved who it is.
	 */
	bool authenticated = strcmp(reply.verdict, "role_not_found") != 0 &&
			     strcmp(reply.verdict, "password_expired") != 0;
	if (authenticated) {
		msg = kiwi_be_write_authentication_ok(NULL);
		if (msg == NULL || od_write(&client->io, &msg) == -1)
			goto done;
	}

	if (strcmp(reply.verdict, "ok") != 0) {
		od_log(&instance->logger, CONTEXT_LOGIN_FUNCTION, client, NULL,
		       "login of user '%s' to database '%s' refused: %s",
		       client->startup.user.value,
		       client->startup.database.value, reply.verdict);
		yb_login_refuse(client, reply.verdict);
		goto done;
	}

	if (!reply.session_done) {
		if (reply.error_code[0] != '\0')
			od_frontend_fatal_forward(client, reply.error_code,
						  "%s", reply.error_message);
		else
			od_frontend_fatal(client, KIWI_CONNECTION_FAILURE,
					  "unable to set up the session");
		goto done;
	}

	if (reply.param_status != NULL &&
	    od_write(&client->io, &reply.param_status) == -1)
		goto done;

	rc = 0;

done:
	client->yb_login_reply = NULL;
	yb_login_reply_free(&reply);
	return rc;
}
