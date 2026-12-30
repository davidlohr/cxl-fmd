/* SPDX-License-Identifier: LGPL-2.1 */
/*
 * CXL Fabric Manager Daemon - Redfish HTTP Server
 *
 * Uses libmicrohttpd to serve Redfish REST API endpoints.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <errno.h>
#include <microhttpd.h>

#include "cxl-fmd.h"
#include "killpoint.h"

/* Maximum request body size (64KB - sufficient for Redfish PATCH) */
#define FMD_MAX_REQUEST_BODY (64 * 1024)

/* The most params a route has room for: the size of each handler's params[] */
#define ROUTE_PARAMS 8

static void free_params(const char **params, int count)
{
	for (int i = 0; i < count; i++) {
		free((void *)params[i]);
		params[i] = NULL;
	}
}

/*
 * Simple pattern matching for routes like:
 * /redfish/v1/Chassis/{chassis_id}/PCIeDevices/{device_id}
 *
 * Returns true if match, fills params array with extracted values.
 * On failure, any allocated params are freed before returning.
 */
static bool match_route(const char *pattern, const char *url,
			const char **params, int max_params)
{
	const char *p = pattern;
	const char *u = url;
	int param_idx = 0;

	while (*p && *u) {
		if (*p == '{') {
			/* Parameter placeholder */
			const char *end = strchr(p, '}');
			if (!end)
				goto fail;

			/* Extract parameter value until next '/' or end */
			const char *val_start = u;
			while (*u && *u != '/')
				u++;

			if (param_idx < max_params) {
				size_t len = u - val_start;
				char *val = malloc(len + 1);
				if (val) {
					memcpy(val, val_start, len);
					val[len] = '\0';
					params[param_idx++] = val;
				}
			}

			p = end + 1;
		} else if (*p == *u) {
			p++;
			u++;
		} else {
			goto fail;
		}
	}

	/* Both should be at end (or pattern has trailing optional parts) */
	if (*p == '\0' && *u == '\0')
		return true;

fail:
	/* Free any params allocated during partial match */
	free_params(params, param_idx);
	return false;
}

/*
 * The headers of every response cxl-fmd makes. OData-Version: "OData
 * version of the payload to which the response conforms", and
 * Cache-Control, which "Shall be supported and indicates whether a
 * response can or cannot be cached" (DSP0266 1.25.0 Table 13, both
 * required). Its value, no-store, is cxl-fmd's choice: a response is the
 * fabric as it was when it was read, which a host, a switch or another
 * request changes under it, and cxl-fmd gives no validator a cache could
 * check one it kept against (no Last-Modified, and an ETag of a
 * Connection only).
 */
static void add_common_headers(struct MHD_Response *response)
{
	MHD_add_response_header(response, "OData-Version", "4.0");
	MHD_add_response_header(response, "Cache-Control", "no-store");
}

/*
 * Add @headers, pairs of name and value ended by a NULL name, if given; a
 * value that is NULL or empty is left out
 */
static void add_headers(struct MHD_Response *response, const char *const *headers)
{
	for (; headers && headers[0]; headers += 2)
		if (headers[1] && headers[1][0])
			MHD_add_response_header(response, headers[0], headers[1]);
}

#define JSON_TYPE "application/json; charset=utf-8"

/*
 * A response of @len bytes of @data, kept as @mode says, as @type, with
 * the headers of every response. NULL if it could not be made, @data
 * freed then if it was to be the response's to free.
 */
static struct MHD_Response *make_response(const void *data, size_t len,
					  enum MHD_ResponseMemoryMode mode,
					  const char *type)
{
	struct MHD_Response *response;

	response = MHD_create_response_from_buffer(len, (void *)data, mode);
	if (!response) {
		if (mode == MHD_RESPMEM_MUST_FREE)
			free((void *)data);
		return NULL;
	}
	MHD_add_response_header(response, "Content-Type", type);
	add_common_headers(response);
	return response;
}

/*
 * A response of @json, which is consumed, or of {} for none; NULL if none
 * could be made. The @odata.etag of a resource that has one is its ETag
 * field too ("An identifier for a specific version of a resource",
 * DSP0266 1.25.0 Table 13).
 */
static struct MHD_Response *json_response(json_t *json)
{
	struct MHD_Response *response;
	char etag[FMD_ETAG_LEN] = "";
	char *body;

	if (json) {
		const char *tag = json_string_value(json_object_get(json, "@odata.etag"));

		if (tag)
			snprintf(etag, sizeof(etag), "%s", tag);
		body = json_dumps(json, JSON_INDENT(2));
		json_decref(json);
	} else {
		body = strdup("{}");
	}
	if (!body)
		return NULL;
	response = make_response(body, strlen(body), MHD_RESPMEM_MUST_FREE, JSON_TYPE);
	if (response && etag[0])
		MHD_add_response_header(response, "ETag", etag);
	return response;
}

/* Queue @response with @status, and drop it */
static enum MHD_Result queue_response(struct MHD_Connection *conn,
				      unsigned int status,
				      struct MHD_Response *response)
{
	enum MHD_Result ret = MHD_queue_response(conn, status, response);

	MHD_destroy_response(response);
	return ret;
}

/*
 * Send @json, which is consumed, with @status and @headers (add_headers())
 */
static enum MHD_Result send_json_headers(struct MHD_Connection *conn,
					 unsigned int status, json_t *json,
					 const char *const *headers)
{
	struct MHD_Response *response = json_response(json);

	if (!response)
		return MHD_NO;
	add_headers(response, headers);
	return queue_response(conn, status, response);
}

/*
 * Send JSON response
 */
static enum MHD_Result send_json_response(struct MHD_Connection *conn,
					  unsigned int status,
					  json_t *json)
{
	return send_json_headers(conn, status, json, NULL);
}

/*
 * Send @body, or the fallback error body if it is NULL, with @status and,
 * if given, an Allow header
 */
static enum MHD_Result send_error_body(struct MHD_Connection *conn,
				       unsigned int status, json_t *body,
				       const char *allow)
{
	struct MHD_Response *response;
	char *text = body ? json_dumps(body, JSON_INDENT(2)) : NULL;

	json_decref(body);
	if (!text)
		text = strdup(fmd_redfish_error_fallback);
	if (!text)
		return MHD_NO;
	response = make_response(text, strlen(text), MHD_RESPMEM_MUST_FREE, JSON_TYPE);
	if (!response)
		return MHD_NO;
	if (allow)
		MHD_add_response_header(response, "Allow", allow);
	return queue_response(conn, status, response);
}

/*
 * An error: @message is cxl-fmd's sentence on it, and @info the Base
 * registry message (fmd_redfish_message()), which is consumed.
 */
static enum MHD_Result send_error(struct MHD_Connection *conn,
				  unsigned int status, const char *message,
				  json_t *info)
{
	return send_error_body(conn, status, fmd_redfish_error_body(message, info),
			       NULL);
}

/* A message of the registry with no argument, with its own Resolution */
#define RF_MSG(id) fmd_redfish_message(id, NULL, NULL, 0)
/*
 * GeneralError with @res, cxl-fmd's Resolution, where the registry has no
 * better message: "When an implementation uses GeneralError from the Base
 * Message Registry in ExtendedInfo, the implementation should include a
 * service-defined value for the Resolution property with this error to
 * indicate how to resolve the problem" (DSP0266 1.25.0 Section 9.5.11.2)
 */
#define RF_GENERAL(res) fmd_redfish_message(FMD_RF_GENERAL_ERROR, res, NULL, 0)
/* PropertyValueError of @prop, at /@prop, or at @ptr */
#define RF_PROPERTY(prop) RF_PROPERTY_AT(prop, "/" prop)
#define RF_PROPERTY_AT(prop, ptr) \
	fmd_redfish_message(FMD_RF_PROPERTY_VALUE_ERROR, NULL, ptr, 1, prop)

/* 404 for @url, which is not a resource of this service */
static enum MHD_Result send_not_found(struct MHD_Connection *conn,
				      const char *url, const char *message)
{
	return send_error(conn, MHD_HTTP_NOT_FOUND, message,
			  fmd_redfish_message(FMD_RF_INVALID_URI, NULL, NULL, 1, url));
}

/*
 * A 400 for a request: MalformedJSON if it has a body that is not JSON,
 * else @info (with no body, or none that is read, what was wrong is not
 * the JSON). @info is consumed either way.
 */
static enum MHD_Result send_bad_body(struct MHD_Connection *conn,
				     const char *body, size_t body_size,
				     const char *message, json_t *info)
{
	json_t *root;

	if (body_size) {
		root = json_loadb(body, body_size, 0, NULL);
		if (!root) {
			json_decref(info);
			info = RF_MSG(FMD_RF_MALFORMED_JSON);
		}
		json_decref(root);
	}
	return send_error(conn, MHD_HTTP_BAD_REQUEST, message, info);
}

/*
 * A DC request the device accepted, whose state could not be read back
 * after it (FMD_DC_ACCEPTED_STALE): 200, with "An error response, with a
 * message that indicates success or any additional relevant messages"
 * (DSP0266 Table 11, for an action), here the Success code with @message,
 * and Base Success in its ExtendedInfo.
 * A DELETE and a PATCH answer the same, where DSP0266 says they "should"
 * return the resource or 204: what cxl-fmd has of the resource is what is
 * stale (cxl-fmd's choice).
 */
static enum MHD_Result send_dc_accepted_stale(struct MHD_Connection *conn,
					      const char *message)
{
	return send_json_response(conn, MHD_HTTP_OK, fmd_redfish_success_body(message));
}

/*
 * An operation started in the background (FMD_OP_STARTED), a Dynamic
 * Capacity add or release the device accepted or a bind or unbind the
 * switch is carrying out: 202 Accepted, the Task, and its monitor in
 * Location. "The response to an asynchronous operation shall return the
 * HTTP 202 Accepted status code and set the Location response header to
 * the URI of a task monitor associated with the task ... If a response
 * body is provided, it shall contain a representation of the Task
 * resource" (DSP0266 1.25.0 Section 12.2). A task that could not be shown
 * (out of memory) is 202 with no body and no Location; it is in the Tasks
 * collection all the same.
 */
static enum MHD_Result send_json_response_with_location(struct MHD_Connection *conn,
							unsigned int status, json_t *json,
							const char *location);

static enum MHD_Result send_task_started(struct MHD_Connection *conn, json_t *task)
{
	char location[256];

	if (!task)
		return send_json_response(conn, MHD_HTTP_ACCEPTED, NULL);
	snprintf(location, sizeof(location), "%s",
		 json_string_value(json_object_get(task, "TaskMonitor")));
	return send_json_response_with_location(conn, MHD_HTTP_ACCEPTED, task,
						location);
}

/* The @odata.id of @json into @location, for a Location; "" if it has none */
static void odata_id_location(json_t *json, char *location, size_t len)
{
	json_t *odata_id = json_object_get(json, "@odata.id");

	if (odata_id && json_is_string(odata_id))
		snprintf(location, len, "%s", json_string_value(odata_id));
	else
		location[0] = '\0';
}

/*
 * A request that would send a command CXL r4.0 Table 8-308 marks O4 for
 * MCTP where fmd_mctp_restricted_allowed() does not let it go
 * (FMD_MCTP_RESTRICTED): 409, nothing sent. Note 4: "Systems capable of
 * management from Mailbox registers and an MCTP-based CCI shall ensure
 * that these commands are not issued as MCTP messages while a device's
 * mailboxes are operational." Base ResourceInUse: a host may be using the
 * device (cxl-fmd's choice).
 */
static enum MHD_Result send_mctp_restricted(struct MHD_Connection *conn)
{
	return send_error(conn, MHD_HTTP_CONFLICT,
			  "Refused: this would send a command that CXL r4.0 Table 8-308 "
			  "note 4 does not let go as an MCTP message while the device's "
			  "mailboxes are operational, which cxl-fmd cannot tell. Nothing "
			  "was sent. Once no host drives the device, the operator can "
			  "start cxl-fmd with --allow-mctp-restricted",
			  fmd_redfish_message(FMD_RF_RESOURCE_IN_USE,
				"Once no host drives the device, start cxl-fmd with "
				"--allow-mctp-restricted and resubmit the request.",
				NULL, 0));
}

/*
 * A request whose command could not have its record written to the
 * operation journal, and synced, before it was sent (FMD_JOURNAL_UNAVAILABLE,
 * src/journal.c): 503, nothing sent. A command without its record is what
 * the journal is there to prevent (cxl-fmd's choice).
 */
static enum MHD_Result send_journal_unavailable(struct MHD_Connection *conn)
{
	return send_error(conn, MHD_HTTP_SERVICE_UNAVAILABLE,
			  "The operation journal could not be written: nothing was sent",
			  fmd_redfish_message(FMD_RF_GENERAL_ERROR,
				"Make the state directory (--state-dir) writable, and "
				"resubmit the request.", NULL, 0));
}

/*
 * An unbind of a Connection on a PBR switch refused, with nothing sent
 * (fmd_redfish_delete_connection() -10 to -13), as the bind of one would
 * be: 400 without --pbr-manage, 409 on a switch that is not this
 * service's or is not read whole, 503 on one not where its path leads
 */
static enum MHD_Result send_unbind_pbr_refused(struct MHD_Connection *conn,
					       int rc)
{
	switch (rc) {
	case -10:
		return send_error(conn, MHD_HTTP_BAD_REQUEST,
				  "The Connection is in a Downstream ES VCS of a PBR switch: this service unbinds there only under --pbr-manage, with an operation journal (--state-dir)",
				  RF_GENERAL("Start the service with --pbr-manage and --state-dir to unbind devices on the switches of a PBR fabric."));
	case -11:
		return send_error(conn, MHD_HTTP_CONFLICT,
				  "The Connection's switch is a PBR switch that is not this service's: another fabric manager's, or one with none (CXL r4.0 Section 7.7.12.2)",
				  RF_GENERAL("None: only the primary fabric manager of a PBR switch unbinds its vPPBs."));
	case -12:
		return send_error(conn, MHD_HTTP_SERVICE_UNAVAILABLE,
				  "The Connection's switch, behind another, is not where its path leads: nothing is sent to it until a re-scan finds it again",
				  fmd_redfish_message(FMD_RF_RESOURCE_IN_USE,
						      FMD_RES_RETRY, NULL, 0));
	default:
		return send_error(conn, MHD_HTTP_CONFLICT,
				  "The Connection's switch is not read whole as a PBR switch (Oem.Cxl.PBR Incomplete): what its Virtual CXL Switches are bound to is not known",
				  RF_GENERAL(FMD_RES_UNSUPPORTED));
	}
}

static enum MHD_Result send_ld_bound(struct MHD_Connection *conn);
static enum MHD_Result send_chunk_unread(struct MHD_Connection *conn);
static enum MHD_Result send_chunk_incomplete(struct MHD_Connection *conn);

/*
 * The answer to a security action (fmd_redfish_ld_security_action() and
 * the Memory aliases), @action at @url: 200 with no body when it was
 * carried out; 404 if there is no such resource or action; 400 for a
 * request that is not right, or that the device answered Invalid Input,
 * Incorrect Passphrase or Invalid Payload Length; 409 for Invalid Security
 * State, a command that may not be sent (send_mctp_restricted()), or an
 * LD a binding exposes (send_ld_bound(); 503 or 409 if that cannot be
 * told, as for a chunk POST); 501
 * if the device's CEL does not list the command, the device answered
 * Unsupported, or cxl-fmd has no route to the LD; 503 for Retry Required
 * or Busy; else 500. cxl-fmd's choices.
 */
static enum MHD_Result send_security_result(struct MHD_Connection *conn, int rc,
					    const char *msg, const char *url,
					    const char *action,
					    const char *body, size_t body_size)
{
	char buf[256];
	unsigned int status;
	const char *what;
	json_t *info;

	switch (rc) {
	case 0:
		return send_json_response(conn, MHD_HTTP_OK, NULL);
	case FMD_MCTP_RESTRICTED:
		return send_mctp_restricted(conn);
	case FMD_BOUND:
		return send_ld_bound(conn);
	case FMD_BOUND_UNREAD:
		return send_chunk_unread(conn);
	case FMD_BOUND_INCOMPLETE:
		return send_chunk_incomplete(conn);
	case -ENOENT:
		return send_not_found(conn, url, "Resource or action not found");
	case -EINVAL:
		status = MHD_HTTP_BAD_REQUEST;
		what = "The request is not valid";
		info = RF_GENERAL(FMD_RES_CORRECT);
		break;
	case -EBUSY:
		status = MHD_HTTP_CONFLICT;
		what = "The device's security state does not allow it";
		info = RF_GENERAL("Bring the device to a security state that "
				  "allows the action, and resubmit the request.");
		break;
	case -EAGAIN:
		status = MHD_HTTP_SERVICE_UNAVAILABLE;
		what = "The device cannot do it now; try again";
		info = fmd_redfish_message(FMD_RF_RESOURCE_IN_USE, FMD_RES_RETRY, NULL, 0);
		break;
	case -EOPNOTSUPP:
		status = MHD_HTTP_NOT_IMPLEMENTED;
		what = "The device does not support the command";
		info = fmd_redfish_message(FMD_RF_ACTION_NOT_SUPPORTED, NULL, NULL, 1,
					   action);
		break;
	default:
		status = MHD_HTTP_INTERNAL_SERVER_ERROR;
		what = "The command failed";
		info = RF_GENERAL(FMD_RES_FAILED);
		break;
	}
	if (msg)
		snprintf(buf, sizeof(buf), "%s: %s", what, msg);
	else
		snprintf(buf, sizeof(buf), "%s", what);
	if (status == MHD_HTTP_BAD_REQUEST)
		return send_bad_body(conn, body, body_size, buf, info);
	return send_error(conn, status, buf, info);
}

/*
 * An error with the Allow header a 405 has to have (RFC 9110 Section
 * 15.5.6), and Base OperationNotAllowed: "This error message should be used
 * together with HTTP status code 405 Method Not Allowed" (Base.1.24.0.json)
 */
static enum MHD_Result send_error_allow(struct MHD_Connection *conn,
					unsigned int status, const char *message,
					const char *allow)
{
	return send_error_body(conn, status,
			       fmd_redfish_error_body(message,
					RF_MSG(FMD_RF_OPERATION_NOT_ALLOWED)),
			       allow);
}

/*
 * The Link header of a resource whose @odata.type is @type: "A Link
 * header containing rel=describedby shall be returned on GET and HEAD
 * requests for Redfish resources. If the referenced JSON Schema is a
 * versioned schema, it shall match the version contained in the value of
 * the @odata.type property returned in this resource" (DSP0266 1.25.0
 * Section 8.2). It is DMTF's published JSON Schema of that very version
 * ("#Chassis.v1_23_0.Chassis" gives Chassis.v1_23_0.json), or the
 * unversioned one of a collection, at the URI that schema gives as its
 * $id (http://redfish.dmtf.org/schemas/v1/...): cxl-fmd serves no JSON
 * Schema of its own (cxl-fmd's choice). Empty for a body that is not a
 * resource (no @odata.type: /redfish, the OData service document), and
 * for a type of cxl-fmd's Oem schema, which has no JSON Schema.
 */
static void describedby_header(const char *type, char *buf, size_t len)
{
	const char *dot;

	buf[0] = '\0';
	if (!type || type[0] != '#' || !strncmp(type, "#Cxl.", 5))
		return;
	type++;
	dot = strrchr(type, '.');
	if (!dot || dot == type)
		return;
	snprintf(buf, len, "<http://redfish.dmtf.org/schemas/v1/%.*s.json>; rel=describedby",
		 (int)(dot - type), type);
}

/* describedby_header() of the JSON text @data, @n bytes */
static void describedby_of_text(const char *data, size_t n, char *buf, size_t len)
{
	json_t *root = json_loadb(data, n, 0, NULL);

	describedby_header(json_string_value(json_object_get(root, "@odata.type")),
			   buf, len);
	json_decref(root);
}

static bool route_exists(struct fmd_ctx *ctx, const char *url);
static void allow_header(struct fmd_ctx *ctx, const char *url, char *buf, size_t len);
static bool deletable(struct fmd_ctx *ctx, const char *url);

/*
 * A chunk POST or DELETE that a switch that can expose the chunk's LD or
 * SLD was read for just before (binding_coverage() in handlers.c), and
 * nothing was sent: a VCS could not be read (503), or the switch, or the
 * heads of the Multi-Headed device, cannot be seen whole (409).
 */
static enum MHD_Result send_chunk_unread(struct MHD_Connection *conn)
{
	return send_error(conn, MHD_HTTP_SERVICE_UNAVAILABLE,
			  "A Virtual CXL Switch that could bind the logical device could not be read: nothing was sent; try again",
			  fmd_redfish_message(FMD_RF_RESOURCE_IN_USE, FMD_RES_UNREAD,
					      NULL, 0));
}

/* A request refused for a binding of the device or LD it names (FMD_BOUND) */
static enum MHD_Result send_ld_bound(struct MHD_Connection *conn)
{
	return send_error(conn, MHD_HTTP_CONFLICT,
			  "A binding exposes the logical device: a Connection, or a vPPB the switch reads bound to it, or Busy; nothing was sent",
			  fmd_redfish_message(FMD_RF_RESOURCE_IN_USE,
				"Delete the Connection that binds the logical "
				"device, or wait for the switch's vPPB to be "
				"unbound or no longer Busy, and resubmit the "
				"request.", NULL, 0));
}

static enum MHD_Result send_chunk_incomplete(struct MHD_Connection *conn)
{
	return send_error(conn, MHD_HTTP_CONFLICT,
			  "Whether a binding exposes the logical device cannot be seen: a switch that could bind it is not read whole (more than 8 Virtual CXL Switches, or more than 32 vPPBs in one), or which head of the Multi-Headed device a binding reaches is not known; nothing was sent",
			  RF_GENERAL("This service does not change memory a binding "
				     "it cannot see may expose: manage this device "
				     "otherwise."));
}

/* A bind or unbind that failed with @err: as its task monitor answers */
static enum MHD_Result send_vppb_failure(struct MHD_Connection *conn,
					 enum fmd_task_kind kind, int err)
{
	json_t *body;
	unsigned int status = fmd_redfish_vppb_failure(kind, err, &body);

	return send_error_body(conn, status, body, NULL);
}

/* The action an action URI names: its last segment */
static const char *action_of(const char *url)
{
	const char *slash = strrchr(url, '/');

	return slash ? slash + 1 : url;
}

/*
 * Cut @url short at "/Actions/", to the resource an action is of; false if
 * it is not an action's
 */
static bool cut_actions(char *url)
{
	char *actions = strstr(url, "/Actions/");

	if (!actions)
		return false;
	*actions = '\0';
	return true;
}

/*
 * Map a negative errno from a DC handler to an HTTP error response, for
 * @url (@action, if the request is one)
 */
static enum MHD_Result send_errno(struct fmd_ctx *ctx,
				  struct MHD_Connection *conn, int rc,
				  const char *msg, const char *url,
				  const char *action,
				  const char *body, size_t body_size)
{
	char target[512];

	if (!msg)
		msg = "Request failed";
	switch (-rc) {
	case ENOENT:
		/* the resource of the URI, or of the action, or one the body names */
		snprintf(target, sizeof(target), "%s", url);
		cut_actions(target);
		if (!route_exists(ctx, target))
			return send_not_found(conn, url, msg);
		return send_error(conn, MHD_HTTP_NOT_FOUND, msg,
				  RF_GENERAL("Name resources that exist in the request "
					     "body, and resubmit it."));
	case EINVAL:
		return send_bad_body(conn, body, body_size, msg,
				     RF_GENERAL(FMD_RES_CORRECT));
	case EBUSY:
	case EEXIST:
		return send_error(conn, MHD_HTTP_CONFLICT, msg,
				  RF_MSG(FMD_RF_RESOURCE_IN_USE));
	case EALREADY:	/* a DC task follows the host and Tag: nothing was sent */
		return send_error(conn, MHD_HTTP_CONFLICT, msg,
				  fmd_redfish_message(FMD_RF_RESOURCE_IN_USE,
					"Wait for the Dynamic Capacity task that follows "
					"this host and Tag to end, then resubmit the "
					"request if it still applies.", NULL, 0));
	case ENOSPC:
		snprintf(target, sizeof(target), "%s", url);
		cut_actions(target);
		return send_error(conn, MHD_HTTP_CONFLICT, msg,
				  fmd_redfish_message(FMD_RF_RESOURCE_EXHAUSTION,
						      NULL, NULL, 1, target));
	case EAGAIN:	/* the device said Retry Required or Busy */
		return send_error(conn, MHD_HTTP_SERVICE_UNAVAILABLE, msg,
				  fmd_redfish_message(FMD_RF_RESOURCE_IN_USE,
						      FMD_RES_RETRY, NULL, 0));
	case EREMOTEIO:	/* whether the device carried it out is not known */
		return send_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR, msg,
				  RF_GENERAL(FMD_RES_OUTCOME_UNKNOWN));
	case EOPNOTSUPP:	/* no route to the CCI: nothing was sent */
		return send_error(conn, MHD_HTTP_NOT_IMPLEMENTED, msg, action ?
				  fmd_redfish_message(FMD_RF_ACTION_NOT_SUPPORTED,
						      NULL, NULL, 1, action) :
				  RF_GENERAL(FMD_RES_UNSUPPORTED));
	default:
		return send_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR, msg,
				  RF_GENERAL(FMD_RES_FAILED));
	}
}

/*
 * Send 204 No Content response (for DELETE success)
 */
static enum MHD_Result send_no_content(struct MHD_Connection *conn)
{
	struct MHD_Response *response;

	response = MHD_create_response_from_buffer(0, NULL, MHD_RESPMEM_PERSISTENT);
	if (!response)
		return MHD_NO;

	add_common_headers(response);

	return queue_response(conn, MHD_HTTP_NO_CONTENT, response);
}

/*
 * Send JSON response with Location header (for POST/create success)
 */
static enum MHD_Result send_json_response_with_location(
	struct MHD_Connection *conn,
	unsigned int status,
	json_t *json,
	const char *location)
{
	struct MHD_Response *response = json_response(json);

	if (!response)
		return MHD_NO;
	if (location)
		MHD_add_response_header(response, "Location", location);
	return queue_response(conn, status, response);
}

/*
 * Send @len bytes of @data, which stay valid (a file compiled in), as
 * @type, with @headers (add_headers())
 */
static enum MHD_Result send_static_response(struct MHD_Connection *conn,
					    unsigned int status,
					    const char *data, size_t len,
					    const char *type,
					    const char *const *headers)
{
	struct MHD_Response *response;

	response = make_response(data, len, MHD_RESPMEM_PERSISTENT, type);
	if (!response)
		return MHD_NO;
	add_headers(response, headers);
	return queue_response(conn, status, response);
}

/*
 * Send XML response (for $metadata), with @headers (add_headers())
 */
static enum MHD_Result send_xml_response(struct MHD_Connection *conn,
					 unsigned int status,
					 const char *xml,
					 const char *const *headers)
{
	struct MHD_Response *response;
	char *body;

	body = strdup(xml);
	if (!body)
		return MHD_NO;

	response = make_response(body, strlen(body), MHD_RESPMEM_MUST_FREE,
				 "application/xml; charset=utf-8");
	if (!response)
		return MHD_NO;
	add_headers(response, headers);
	return queue_response(conn, status, response);
}

/*
 * Normalize URL by stripping trailing slash (except for root "/")
 * Returns a newly allocated string that must be freed.
 */
static char *normalize_url(const char *url)
{
	size_t len = strlen(url);
	char *normalized = strdup(url);

	if (normalized && len > 1 && normalized[len - 1] == '/')
		normalized[len - 1] = '\0';

	return normalized;
}

/* Per-connection context for request body accumulation */
struct request_context {
	char *body;
	size_t body_size;
	size_t body_alloc;
	int error;  /* 0 = ok, 413 = body too large, 500 = alloc failed */
};

static struct request_context *request_context_new(void)
{
	return calloc(1, sizeof(struct request_context));
}

static void request_context_free(struct request_context *rctx)
{
	if (rctx) {
		free(rctx->body);
		free(rctx);
	}
}

/*
 * Append data to request body buffer.
 * Returns:
 *   0: success
 *  -1: body too large (HTTP 413)
 *  -2: allocation failed (HTTP 500)
 */
static int request_context_append(struct request_context *rctx,
				  const char *data, size_t size)
{
	size_t new_size;

	/* Check for overflow in size calculation */
	if (size > SIZE_MAX - rctx->body_size)
		return -1;

	new_size = rctx->body_size + size;

	/* Enforce maximum body size */
	if (new_size > FMD_MAX_REQUEST_BODY)
		return -1;

	if (new_size > rctx->body_alloc) {
		size_t new_alloc = rctx->body_alloc ? rctx->body_alloc * 2 : 4096;
		while (new_alloc < new_size) {
			/* Check for overflow in doubling */
			if (new_alloc > SIZE_MAX / 2)
				return -2;
			new_alloc *= 2;
		}
		char *new_body = realloc(rctx->body, new_alloc);
		if (!new_body)
			return -2;
		rctx->body = new_body;
		rctx->body_alloc = new_alloc;
	}
	memcpy(rctx->body + rctx->body_size, data, size);
	rctx->body_size = new_size;
	return 0;
}

/*
 * In route_get(): when the URL matches @pattern, answer with @get, made
 * with the params it filled, or 404 if that is NULL
 */
#define GET_ROUTE(pattern, get)						\
	do {								\
		if (match_route(pattern, norm_url, params, ROUTE_PARAMS)) { \
			response = (get);				\
			free_params(params, ROUTE_PARAMS);		\
			if (response)					\
				goto ok;				\
			goto not_found;					\
		}							\
	} while (0)

/*
 * GET @url. With @exists, nothing is sent: *@exists is whether @url is a
 * resource this service serves, for route_exists(). The builders called
 * here only read what cxl-fmd holds: none sends a command.
 */
static enum MHD_Result route_get(struct fmd_ctx *ctx,
				 struct MHD_Connection *conn,
				 const char *url, bool *exists)
{
	const char *params[ROUTE_PARAMS] = {0};
	json_t *response = NULL;
	char *norm_url;
	/*
	 * A 200 has an Allow header: it "Shall be returned with the HTTP 200
	 * (OK) status code with any GET or HEAD operation to indicate the
	 * other allowable operations for this resource" (DSP0266 1.25.0
	 * Table 13), as a 405 of the resource has it (allow_header())
	 */
	char allow[64];
	char link[256] = "";
	const char *const headers[] = { "Allow", allow, "Link", link, NULL };

	norm_url = normalize_url(url);
	if (!norm_url) {
		if (exists) {
			*exists = false;
			return MHD_YES;
		}
		return send_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
				  "Memory allocation failed",
				  RF_MSG(FMD_RF_INTERNAL_ERROR));
	}

	if (!exists)
		fmd_dbg(ctx, "GET %s", norm_url);

	/* Route matching */
	if (strcmp(norm_url, "/redfish") == 0) {
		response = json_pack("{s:s}", "v1", "/redfish/v1/");
		goto ok;
	}

	if (strcmp(norm_url, "/redfish/v1") == 0) {
		response = fmd_redfish_service_root(ctx);
		goto ok;
	}

	if (strcmp(norm_url, "/redfish/v1/odata") == 0) {
		response = fmd_redfish_odata(ctx);
		goto ok;
	}

	if (strcmp(norm_url, "/redfish/v1/$metadata") == 0) {
		char *metadata;

		if (exists) {
			free(norm_url);
			*exists = true;
			return MHD_YES;
		}
		metadata = fmd_redfish_metadata(ctx);
		free(norm_url);
		if (!metadata)
			return send_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
					  "Failed to generate metadata",
					  RF_MSG(FMD_RF_INTERNAL_ERROR));
		allow_header(ctx, url, allow, sizeof(allow));
		enum MHD_Result ret = send_xml_response(conn, MHD_HTTP_OK, metadata,
							headers);
		free(metadata);
		return ret;
	}

	if (match_route("/redfish/v1/Schemas/{file}", norm_url, params, ROUTE_PARAMS)) {
		size_t len;
		const char *data = fmd_redfish_schema_file(params[0], &len);

		free_params(params, ROUTE_PARAMS);
		if (!data)
			goto not_found;
		free(norm_url);
		if (exists) {
			*exists = true;
			return MHD_YES;
		}
		allow_header(ctx, url, allow, sizeof(allow));
		return send_static_response(conn, MHD_HTTP_OK, data, len,
					    "application/xml; charset=utf-8", headers);
	}

	if (strcmp(norm_url, "/redfish/v1/Registries") == 0) {
		response = fmd_redfish_registries(ctx);
		goto ok;
	}

	if (match_route("/redfish/v1/Registries/{file}", norm_url, params, ROUTE_PARAMS)) {
		size_t len;
		const char *data = fmd_redfish_registry_file(params[0], &len);

		if (data) {
			free_params(params, ROUTE_PARAMS);
			free(norm_url);
			if (exists) {
				*exists = true;
				return MHD_YES;
			}
			allow_header(ctx, url, allow, sizeof(allow));
			describedby_of_text(data, len, link, sizeof(link));
			return send_static_response(conn, MHD_HTTP_OK, data, len,
						    JSON_TYPE, headers);
		}
		response = fmd_redfish_registry(ctx, params[0]);
		free_params(params, ROUTE_PARAMS);
		if (response)
			goto ok;
		goto not_found;
	}

	if (strcmp(norm_url, "/redfish/v1/Systems") == 0) {
		response = fmd_redfish_systems_collection(ctx);
		goto ok;
	}

	GET_ROUTE("/redfish/v1/Systems/{sys}", fmd_redfish_system(ctx, params[0]));

	GET_ROUTE("/redfish/v1/Systems/{sys}/MemoryDomains",
		  fmd_redfish_system_memory_domains(ctx, params[0]));

	GET_ROUTE("/redfish/v1/Systems/{sys}/MemoryDomains/{dom}",
		  fmd_redfish_system_memory_domain(ctx, params[0], params[1]));

	GET_ROUTE("/redfish/v1/Systems/{sys}/MemoryDomains/{dom}/MemoryChunks",
		  fmd_redfish_system_memory_chunks(ctx, params[0], params[1]));

	GET_ROUTE("/redfish/v1/Systems/{sys}/MemoryDomains/{dom}/MemoryChunks/{chunk}",
		  fmd_redfish_system_memory_chunk(ctx, params[0], params[1], params[2]));

	if (strcmp(norm_url, "/redfish/v1/Managers") == 0) {
		response = fmd_redfish_managers_collection(ctx);
		goto ok;
	}

	if (strcmp(norm_url, "/redfish/v1/SessionService/Sessions") == 0) {
		response = fmd_redfish_sessions_collection(ctx);
		goto ok;
	}

	if (strcmp(norm_url, "/redfish/v1/Fabrics") == 0) {
		response = fmd_redfish_fabrics_collection(ctx);
		goto ok;
	}

	GET_ROUTE("/redfish/v1/Fabrics/{id}", fmd_redfish_fabric(ctx, params[0]));

	GET_ROUTE("/redfish/v1/Fabrics/{id}/Switches",
		  fmd_redfish_switches_collection(ctx, params[0]));

	GET_ROUTE("/redfish/v1/Fabrics/{id}/Switches/{sw}",
		  fmd_redfish_switch(ctx, params[0], params[1]));

	GET_ROUTE("/redfish/v1/Fabrics/{id}/Switches/{sw}/Ports",
		  fmd_redfish_ports_collection(ctx, params[0], params[1]));

	GET_ROUTE("/redfish/v1/Fabrics/{id}/Switches/{sw}/Ports/{port}",
		  fmd_redfish_port(ctx, params[0], params[1], params[2]));

	GET_ROUTE("/redfish/v1/Fabrics/{id}/Switches/{sw}/Ports/{port}/Metrics",
		  fmd_redfish_port_metrics(ctx, params[0], params[1], params[2]));

	GET_ROUTE("/redfish/v1/Fabrics/{id}/Switches/{sw}/VCSs",
		  fmd_redfish_vcs_collection(ctx, params[0], params[1]));

	GET_ROUTE("/redfish/v1/Fabrics/{id}/Switches/{sw}/VCSs/{vcs}",
		  fmd_redfish_vcs(ctx, params[0], params[1], params[2]));

	GET_ROUTE("/redfish/v1/Fabrics/{id}/Switches/{sw}/VCSs/{vcs}/VPPBs",
		  fmd_redfish_vppb_collection(ctx, params[0], params[1], params[2]));

	GET_ROUTE("/redfish/v1/Fabrics/{id}/Switches/{sw}/VCSs/{vcs}/VPPBs/{vppb}",
		  fmd_redfish_vppb(ctx, params[0], params[1], params[2], params[3]));

	GET_ROUTE("/redfish/v1/Fabrics/{id}/Switches/{sw}/VCSs/{vcs}/VPPBs/{vppb}/BindPIDActionInfo",
		  fmd_redfish_bind_pid_action_info(ctx, params[0], params[1],
						   params[2], params[3]));

	GET_ROUTE("/redfish/v1/Fabrics/{id}/Endpoints",
		  fmd_redfish_endpoints_collection(ctx, params[0]));

	GET_ROUTE("/redfish/v1/Fabrics/{id}/Endpoints/{ep}",
		  fmd_redfish_endpoint(ctx, params[0], params[1]));

	/*
	 * Tasks: binds and unbinds a switch carries out in the background,
	 * and Dynamic Capacity adds and releases, followed on what cxl-fmd
	 * sees of the host
	 */
	if (strcmp(norm_url, "/redfish/v1/TaskService") == 0) {
		response = fmd_redfish_task_service(ctx);
		if (response)
			goto ok;
		goto not_found;
	}

	if (strcmp(norm_url, "/redfish/v1/TaskService/Tasks") == 0) {
		response = fmd_redfish_tasks(ctx);
		if (response)
			goto ok;
		goto not_found;
	}

	GET_ROUTE("/redfish/v1/TaskService/Tasks/{task}", fmd_redfish_task(ctx, params[0]));

	/*
	 * The task monitor: 202 and the task while the operation runs, then
	 * what the request that started it would have been answered with.
	 */
	if (match_route("/redfish/v1/TaskService/TaskMonitors/{task}", norm_url,
			params, ROUTE_PARAMS)) {
		char location[256];
		int status = fmd_redfish_task_monitor(ctx, params[0], &response,
						      location, sizeof(location));

		free_params(params, ROUTE_PARAMS);
		free(norm_url);
		if (exists) {
			json_decref(response);
			*exists = status != 404;
			return MHD_YES;
		}
		if (status == 404)
			return send_not_found(conn, url, location[0] ?
					      "The Connection this bind made is no "
					      "longer there, or not known to be: "
					      "it has been unbound since, or may "
					      "have been. Its Task is still served" :
					      "Task not found");
		if (status == 204)
			return send_no_content(conn);
		if (status >= 400)
			return send_error_body(conn, status, response, NULL);
		if (location[0] && deletable(ctx, location)) {
			/*
			 * "If a service supports cancellation of a task, the
			 * Allow header shall contain DELETE for the task
			 * monitor" (DSP0266 1.25.0 Section 12.2)
			 */
			const char *const hdrs[] = { "Location", location,
						     "Allow", "GET, DELETE", NULL };

			return send_json_headers(conn, status, response, hdrs);
		}
		if (location[0])
			return send_json_response_with_location(conn, status,
								response, location);
		if (status == MHD_HTTP_OK) {
			allow_header(ctx, url, allow, sizeof(allow));
			describedby_header(json_string_value(json_object_get(response,
							"@odata.type")), link, sizeof(link));
			return send_json_headers(conn, status, response, headers);
		}
		return send_json_response(conn, status, response);
	}

	GET_ROUTE("/redfish/v1/Fabrics/{id}/Connections",
		  fmd_redfish_connections_collection(ctx, params[0]));

	GET_ROUTE("/redfish/v1/Fabrics/{id}/Connections/{conn}",
		  fmd_redfish_connection(ctx, params[0], params[1]));

	GET_ROUTE("/redfish/v1/Fabrics/{id}/Zones", fmd_redfish_zones_collection(ctx, params[0]));

	GET_ROUTE("/redfish/v1/Fabrics/{id}/Zones/{zone}",
		  fmd_redfish_zone(ctx, params[0], params[1]));

	if (strcmp(norm_url, "/redfish/v1/Chassis") == 0) {
		response = fmd_redfish_chassis_collection(ctx);
		goto ok;
	}

	GET_ROUTE("/redfish/v1/Chassis/{id}", fmd_redfish_chassis(ctx, params[0]));

	GET_ROUTE("/redfish/v1/Chassis/{id}/PCIeDevices",
		  fmd_redfish_pcie_devices(ctx, params[0]));

	GET_ROUTE("/redfish/v1/Chassis/{id}/PCIeDevices/{dev}",
		  fmd_redfish_pcie_device(ctx, params[0], params[1]));

	GET_ROUTE("/redfish/v1/Chassis/{id}/PCIeDevices/{dev}/CXLLogicalDevices",
		  fmd_redfish_cxl_logical_devices(ctx, params[0], params[1]));

	GET_ROUTE("/redfish/v1/Chassis/{id}/PCIeDevices/{dev}/CXLLogicalDevices/{ld}",
		  fmd_redfish_cxl_logical_device(ctx, params[0], params[1], params[2]));

	/* Dynamic capacity: MemoryRegions (per LD) and MemoryExtents (per device) */
	GET_ROUTE("/redfish/v1/Chassis/{id}/PCIeDevices/{dev}/CXLLogicalDevices/{ld}/MemoryRegions",
		  fmd_redfish_dc_memory_regions(ctx, params[0], params[1], params[2]));

	GET_ROUTE("/redfish/v1/Chassis/{id}/PCIeDevices/{dev}/CXLLogicalDevices/{ld}/MemoryRegions/{region}",
		  fmd_redfish_dc_memory_region(ctx, params[0], params[1], params[2], params[3]));

	GET_ROUTE("/redfish/v1/Chassis/{id}/PCIeDevices/{dev}/MemoryExtents",
		  fmd_redfish_dc_memory_extents(ctx, params[0], params[1]));

	GET_ROUTE("/redfish/v1/Chassis/{id}/PCIeDevices/{dev}/MemoryExtents/{ext}",
		  fmd_redfish_dc_memory_extent(ctx, params[0], params[1], params[2]));

	/* Memory Collection and Memory resources */
	GET_ROUTE("/redfish/v1/Chassis/{id}/Memory",
		  fmd_redfish_memory_collection(ctx, params[0]));

	/*
	 * CXL event records: the log services of a switch's Chassis, and the
	 * DeviceLog of each CXL logical device (src/event_log.c)
	 */
	GET_ROUTE("/redfish/v1/Chassis/{id}/LogServices",
		  fmd_redfish_switch_log(ctx, params[0], NULL, "services", 0));

	GET_ROUTE("/redfish/v1/Chassis/{id}/LogServices/{log}",
		  fmd_redfish_switch_log(ctx, params[0], params[1], "service", 0));

	GET_ROUTE("/redfish/v1/Chassis/{id}/LogServices/{log}/Entries",
		  fmd_redfish_switch_log(ctx, params[0], params[1], "entries", 0));

	GET_ROUTE("/redfish/v1/Chassis/{id}/LogServices/{log}/Entries/{entry}",
		  fmd_redfish_switch_log(ctx, params[0], params[1], "entry", atoi(params[2])));

	GET_ROUTE("/redfish/v1/Chassis/{id}/PCIeDevices/{dev}/CXLLogicalDevices/{ld}/DeviceLog",
		  fmd_redfish_ld_log(ctx, params[0], params[1], params[2], "service", 0));

	GET_ROUTE("/redfish/v1/Chassis/{id}/PCIeDevices/{dev}/CXLLogicalDevices/{ld}/DeviceLog/Entries",
		  fmd_redfish_ld_log(ctx, params[0], params[1], params[2], "entries", 0));

	GET_ROUTE("/redfish/v1/Chassis/{id}/PCIeDevices/{dev}/CXLLogicalDevices/{ld}/DeviceLog/Entries/{entry}",
		  fmd_redfish_ld_log(ctx, params[0], params[1], params[2], "entry", atoi(params[3])));

	GET_ROUTE("/redfish/v1/Chassis/{id}/Memory/{mem}",
		  fmd_redfish_memory(ctx, params[0], params[1]));

	GET_ROUTE("/redfish/v1/Chassis/{id}/Memory/{mem}/MemoryMetrics",
		  fmd_redfish_memory_metrics(ctx, params[0], params[1]));

	GET_ROUTE("/redfish/v1/Chassis/{id}/MemoryDomains",
		  fmd_redfish_memory_domains(ctx, params[0]));

	GET_ROUTE("/redfish/v1/Chassis/{id}/MemoryDomains/{dom}",
		  fmd_redfish_memory_domain(ctx, params[0], params[1]));

	GET_ROUTE("/redfish/v1/Chassis/{id}/MemoryDomains/{dom}/MemoryChunks",
		  fmd_redfish_memory_chunks(ctx, params[0], params[1]));

	GET_ROUTE("/redfish/v1/Chassis/{id}/MemoryDomains/{dom}/MemoryChunks/{chunk}",
		  fmd_redfish_memory_chunk(ctx, params[0], params[1], params[2]));

not_found:
	free(norm_url);
	if (exists) {
		*exists = false;
		return MHD_YES;
	}
	return send_not_found(conn, url, "Resource not found");

ok:
	free(norm_url);
	if (exists) {
		*exists = response != NULL;
		json_decref(response);
		return MHD_YES;
	}
	allow_header(ctx, url, allow, sizeof(allow));
	describedby_header(json_string_value(json_object_get(response, "@odata.type")),
			   link, sizeof(link));
	return send_json_headers(conn, MHD_HTTP_OK, response, headers);
}

#undef GET_ROUTE

static enum MHD_Result handle_request_get(struct fmd_ctx *ctx,
					  struct MHD_Connection *conn,
					  const char *url)
{
	return route_get(ctx, conn, url, NULL);
}

/* Whether @url is a resource a GET of answers 200 (or 202, a task monitor) */
static bool route_exists(struct fmd_ctx *ctx, const char *url)
{
	bool exists = false;

	route_get(ctx, NULL, url, &exists);
	return exists;
}

/*
 * The routes of resources that take more than GET, as the handlers below
 * serve them. A direct-attached Connection takes no DELETE (rc -4 there),
 * so allow_header() leaves it out for one.
 */
static const char *const post_routes[] = {
	"/redfish/v1/Fabrics/{id}/Connections",
	"/redfish/v1/Chassis/{id}/MemoryDomains/{dom}/MemoryChunks",
};

static const char *const patch_routes[] = {
	"/redfish/v1/Chassis/{id}/PCIeDevices/{dev}",
	"/redfish/v1/Chassis/{id}/Memory/{mem}",
	"/redfish/v1/Chassis/{id}/PCIeDevices/{dev}/CXLLogicalDevices/{ld}/MemoryRegions/{region}",
};

static const char *const delete_routes[] = {
	"/redfish/v1/Chassis/{id}/MemoryDomains/{dom}/MemoryChunks/{chunk}",
	"/redfish/v1/Fabrics/{id}/Connections/{conn}",
	"/redfish/v1/Chassis/{id}/PCIeDevices/{dev}/MemoryExtents/{ext}",
	"/redfish/v1/TaskService/TaskMonitors/{task}",
};

static bool matches_any(const char *const *routes, size_t n, const char *url)
{
	const char *params[ROUTE_PARAMS] = {0};

	for (size_t i = 0; i < n; i++) {
		if (match_route(routes[i], url, params, ROUTE_PARAMS)) {
			free_params(params, ROUTE_PARAMS);
			return true;
		}
	}
	return false;
}

/*
 * A switch-attached Connection: one a DELETE unbinds; a task monitor: one
 * of a task a DELETE cancels (fmd_task_cancellable())
 */
static bool deletable(struct fmd_ctx *ctx, const char *url)
{
	const char *params[ROUTE_PARAMS] = {0};
	json_t *conn;
	bool ok;

	if (match_route("/redfish/v1/TaskService/TaskMonitors/{task}", url, params, ROUTE_PARAMS)) {
		pthread_mutex_lock(&ctx->dcd_lock);
		ok = fmd_task_cancellable(fmd_task_find(ctx, params[0]));
		pthread_mutex_unlock(&ctx->dcd_lock);
		free_params(params, ROUTE_PARAMS);
		return ok;
	}
	if (!match_route("/redfish/v1/Fabrics/{id}/Connections/{conn}", url, params, ROUTE_PARAMS))
		return true;
	conn = fmd_redfish_connection(ctx, params[0], params[1]);
	free_params(params, ROUTE_PARAMS);
	/* only a vPPB binding has ForceUnbind (conn_json()) */
	ok = conn && json_object_get(conn, "Actions");
	json_decref(conn);
	return ok;
}

/*
 * The Allow header of the resource at @url: the methods it takes, which a
 * 405 has to list ("The response shall include an Allow header that
 * provides a list of methods that the resource identified by the URI in
 * the client request supports", DSP0266 1.25.0, Table 13), and a 200 to a
 * GET too (route_get()).
 */
static void allow_header(struct fmd_ctx *ctx, const char *url, char *buf, size_t len)
{
	char *norm_url = normalize_url(url);
	const char *u = norm_url ? norm_url : url;

	snprintf(buf, len, "GET%s%s%s",
		 matches_any(post_routes, ARRAY_SIZE(post_routes), u) ? ", POST" : "",
		 matches_any(patch_routes, ARRAY_SIZE(patch_routes), u) ? ", PATCH" : "",
		 matches_any(delete_routes, ARRAY_SIZE(delete_routes), u) &&
		 deletable(ctx, u) ? ", DELETE" : "");
	free(norm_url);
}

/*
 * The answer to @method on @url when no handler takes it: 405 with an
 * Allow header if @url is a resource ("If the resource exists but does not
 * support the requested operation, services shall return the HTTP 405
 * Method Not Allowed status code", DSP0266 1.25.0 Section 7.5.3), else 404.
 */
static enum MHD_Result send_method_not_allowed(struct fmd_ctx *ctx,
					       struct MHD_Connection *conn,
					       const char *method, const char *url)
{
	char allow[64], msg[96];

	if (!route_exists(ctx, url))
		return send_not_found(conn, url, "Resource not found");
	allow_header(ctx, url, allow, sizeof(allow));
	snprintf(msg, sizeof(msg), "%.16s is not supported for this resource", method);
	return send_error_allow(conn, MHD_HTTP_METHOD_NOT_ALLOWED, msg, allow);
}

/*
 * Whether @method on @url is one a handler takes, of a resource that is
 * there: what would be answered 2xx were it not for a precondition, and
 * not 404 or 405. An action is taken to be there when its resource is,
 * but on a Connection, where it has to be the one the Connection has.
 */
static bool takes_method(struct fmd_ctx *ctx, const char *method,
			 const char *url)
{
	char *norm_url = normalize_url(url);
	bool takes = false;

	if (!norm_url)
		return false;
	if (!strcmp(method, "POST")) {
		const char *params[ROUTE_PARAMS] = {0};
		bool unbind = match_route("/redfish/v1/Fabrics/{id}/Connections/{conn}"
					  "/Actions/Oem/Cxl.ForceUnbind",
					  norm_url, params, ROUTE_PARAMS);

		free_params(params, ROUTE_PARAMS);
		if (cut_actions(norm_url)) {
			takes = route_exists(ctx, norm_url);
			/*
			 * A Connection's action is evaluated against the
			 * Connection (precondition_target()), so it has to
			 * be one the Connection has: one it does not is 404,
			 * or 400 on a direct-attached Connection, whatever
			 * the precondition.
			 */
			if (takes && match_route("/redfish/v1/Fabrics/{id}/Connections/{conn}",
						 norm_url, params, ROUTE_PARAMS)) {
				free_params(params, ROUTE_PARAMS);
				takes = unbind && deletable(ctx, norm_url);
			}
		} else {
			takes = matches_any(post_routes, ARRAY_SIZE(post_routes), norm_url) &&
				route_exists(ctx, norm_url);
		}
	} else if (!strcmp(method, "PATCH")) {
		takes = matches_any(patch_routes, ARRAY_SIZE(patch_routes), norm_url) &&
			route_exists(ctx, norm_url);
	} else if (!strcmp(method, "DELETE")) {
		takes = matches_any(delete_routes, ARRAY_SIZE(delete_routes), norm_url) &&
			route_exists(ctx, norm_url) && deletable(ctx, norm_url);
	}
	free(norm_url);
	return takes;
}

/* The field lines of one precondition header of a request */
struct precondition {
	const char *name;	/* "If-Match" or "If-None-Match" */
	const char *etag;	/* the entity tag there is to match, if any */
	unsigned int lines;	/* field lines of it, empty ones too */
	unsigned int values;	/* those that are not empty */
	bool star;		/* the one that is not empty is "*" */
	bool other;		/* a value is not a list of entity tags */
	unsigned int tags;	/* entity tags listed */
	bool strong;		/* a listed tag is @etag, neither of them weak */
	bool weak;		/* a listed tag is @etag, weak or not */
};

static bool ows(char c)
{
	return c == ' ' || c == '\t';
}

/*
 * The entity tags of @len bytes of @value, a field line of @p: "entity-tag
 * = [ weak ] opaque-tag", "weak = %s"W/"", "opaque-tag = DQUOTE *etagc
 * DQUOTE" (RFC 9110 Section 8.8.3), in a list ("#entity-tag", Sections
 * 13.1.1 and 13.1.2) whose empty elements are ignored (Section 5.6.1.2).
 * A tag that is @p->etag is noted, as the strong comparison has it ("two
 * entity tags are equivalent if both are not weak and their opaque-tags
 * match character-by-character") and as the weak one has ("if their
 * opaque-tags match character-by-character, regardless of either or both
 * being tagged as "weak"", Section 8.8.3.2); cxl-fmd's own are never weak.
 * Anything that is not such a list is noted too.
 */
static void list_entity_tags(struct precondition *p, const char *value, size_t len)
{
	size_t i = 0;

	while (i < len) {
		bool weak = false;
		size_t start, end;

		if (ows(value[i]) || value[i] == ',') {
			i++;
			continue;
		}
		if (len - i >= 2 && value[i] == 'W' && value[i + 1] == '/') {
			weak = true;
			i += 2;
		}
		start = i;
		if (i == len || value[i] != '"') {
			p->other = true;
			return;
		}
		for (i++; i < len && value[i] != '"'; i++) {
			unsigned char c = value[i];

			/* etagc: %x21 / %x23-7E / obs-text */
			if (c < 0x21 || c == 0x7f) {
				p->other = true;
				return;
			}
		}
		if (i == len) {
			p->other = true;
			return;
		}
		end = ++i;
		while (i < len && ows(value[i]))
			i++;
		if (i < len && value[i] != ',') {
			p->other = true;
			return;
		}
		p->tags++;
		if (p->etag && strlen(p->etag) == end - start &&
		    !memcmp(p->etag, value + start, end - start)) {
			p->weak = true;
			if (!weak)
				p->strong = true;
		}
	}
}

/*
 * One header field line: the field name compared without case (RFC 9110
 * Section 5.1, "Field names are case-insensitive"), its value without
 * OWS around it. Nothing allocated.
 */
static enum MHD_Result count_precondition(void *cls, enum MHD_ValueKind kind,
					  const char *key, const char *value)
{
	struct precondition *p = cls;
	size_t len;

	(void)kind;
	if (!key || strcasecmp(key, p->name))
		return MHD_YES;
	p->lines++;
	if (!value)
		return MHD_YES;
	while (ows(*value))
		value++;
	len = strlen(value);
	while (len && ows(value[len - 1]))
		len--;
	if (!len)
		return MHD_YES;
	p->values++;
	p->star = len == 1 && value[0] == '*';
	list_entity_tags(p, value, len);
	return MHD_YES;
}

/*
 * Whether the field value of @p, all its field lines taken as one (RFC
 * 9110 Section 5.3, "by appending each subsequent field line value to the
 * initial field line value in order, separated by a comma"), is exactly
 * "*": one line that is not empty, and that is "*". An empty line adds
 * only an empty list element ("A recipient MUST parse and ignore a
 * reasonable number of empty list elements", Section 5.6.1.2).
 */
static bool precondition_star(const struct precondition *p)
{
	return p->values == 1 && p->star;
}

/*
 * A condition on the DELETE of a Connection, or on its #Cxl.ForceUnbind,
 * is evaluated against the Connection the switch has now: its VCSs are
 * read first, and the request, carried out, looks its Connection up in
 * that same read (fmd_redfish_connection_read()). Evaluated against the
 * last read, a binding undone and made again since would be taken for no
 * Connection (and the condition ignored, as for a 404) or for the one
 * before it, and the request then undo it. No other request to a
 * Connection reads. Returns false if the VCS could not be read.
 */
static bool connection_read(struct fmd_ctx *ctx, const char *method,
			    const char *url)
{
	const char *params[ROUTE_PARAMS] = {0};
	char *norm_url = normalize_url(url);
	bool match = false, read = true;

	if (!norm_url)
		return true;
	if (!strcmp(method, "DELETE"))
		match = match_route("/redfish/v1/Fabrics/{id}/Connections/{conn}",
				    norm_url, params, ROUTE_PARAMS);
	else if (!strcmp(method, "POST"))
		match = match_route("/redfish/v1/Fabrics/{id}/Connections/{conn}"
				    "/Actions/Oem/Cxl.ForceUnbind",
				    norm_url, params, ROUTE_PARAMS);
	if (match && !strcmp(params[0], "CXL"))
		read = fmd_redfish_connection_read(ctx, params[1]);
	if (match)
		free_params(params, ROUTE_PARAMS);
	free(norm_url);
	return read;
}

/*
 * What a condition of a request for @url is evaluated against. A resource
 * or a collection is its own; an action has no representation, but one of
 * a Connection is evaluated against the Connection (cxl-fmd's choice):
 * #Cxl.ForceUnbind undoes it as a DELETE of it does, and a client that
 * means the binding it read can say so of either. Returns whether there
 * is a current representation; the entity tag of it, if it has one, is
 * put into @etag, which is left empty if not. A Connection has one, and a
 * MemoryExtent.
 */
static bool precondition_target(struct fmd_ctx *ctx, const char *url,
				char *etag, size_t len)
{
	const char *params[ROUTE_PARAMS] = {0};
	char *norm_url = normalize_url(url);
	bool action, exists;
	json_t *conn = NULL;

	etag[0] = '\0';
	if (!norm_url)
		return false;
	action = cut_actions(norm_url);
	exists = !action;
	if (match_route("/redfish/v1/Fabrics/{id}/Connections/{conn}", norm_url,
			params, ROUTE_PARAMS)) {
		conn = fmd_redfish_connection(ctx, params[0], params[1]);
		free_params(params, ROUTE_PARAMS);
	} else if (!action &&
		   match_route("/redfish/v1/Chassis/{id}/PCIeDevices/{dev}/MemoryExtents/{ext}",
			       norm_url, params, ROUTE_PARAMS)) {
		/* a MemoryExtent, as its GET has it now */
		conn = fmd_redfish_dc_memory_extent(ctx, params[0], params[1], params[2]);
		exists = conn != NULL;
		free_params(params, ROUTE_PARAMS);
	}
	if (conn) {
		const char *tag = json_string_value(json_object_get(conn, "@odata.etag"));

		exists = true;
		if (tag)
			snprintf(etag, len, "%s", tag);
		json_decref(conn);
	}
	free(norm_url);
	return exists;
}

/*
 * A POST, PATCH or DELETE with If-Match or If-None-Match is carried out
 * or answered 412, nothing done, as RFC 9110 has the conditions evaluated
 * ("the origin server MUST evaluate the If-Match condition per Section
 * 13.2 prior to performing the method", Section 13.1.1, and the same of
 * If-None-Match, Section 13.1.2), in the order of Section 13.2.2: If-Match
 * first, then If-None-Match; If-Unmodified-Since and the others are not
 * evaluated (cxl-fmd keeps no modification dates). Only a Connection
 * (fmd_conn_etag()) and a MemoryExtent (fmd_dc_extent_etag()) have an
 * entity tag: of any other resource no entity tag a client sends can
 * match the one of a representation. What a condition is
 * evaluated against is precondition_target()'s: under fabric_lock held
 * for writing, as the request is carried out, so that the binding a tag
 * is compared with is the one the request then undoes.
 *
 * - If-Match: "1. If the field value is "*", the condition is true if the
 *   origin server has a current representation for the target resource.
 *   2. If the field value is a list of entity tags, the condition is true
 *   if any of the listed tags match the entity tag of the selected
 *   representation. 3. Otherwise, the condition is false." So "*" is true
 *   on a resource or collection there is (a GET of it answers 200), and
 *   false on an action, which has no representation (a GET of it is 404),
 *   but on one of a Connection; a list of entity tags is true if one of
 *   them is the Connection's or the MemoryExtent's ("An origin server
 *   MUST use the strong comparison function when comparing entity tags
 *   for If-Match"), and false of anything else; and so is any other
 *   value.
 * - If-None-Match: "1. If the field value is "*", the condition is false
 *   if the origin server has a current representation for the target
 *   resource. 2. If the field value is a list of entity tags, the
 *   condition is false if one of the listed tags matches the entity tag
 *   of the selected representation. 3. Otherwise, the condition is true."
 *   So "*" is false on a resource or collection there is, and true on an
 *   action but one of a Connection; a list is false if one of its tags is
 *   the Connection's or the MemoryExtent's ("A recipient MUST use the
 *   weak comparison function when comparing entity tags for
 *   If-None-Match"); anything else is true.
 *
 * A condition that is false: "An origin server that evaluates an If-Match
 * condition MUST NOT perform the requested method if the condition
 * evaluates to false" (Section 13.1.1), and for If-None-Match "the 412
 * (Precondition Failed) status code for all other request methods"
 * (Section 13.1.2). cxl-fmd answers 412 for both: the "MAY respond with a
 * 2xx" of a change already made is not taken (cxl-fmd's choice). A
 * request answered 404 or 405 without the headers is answered so with
 * them, nothing evaluated ("A server MUST ignore all received
 * preconditions if its response to the same request without those
 * conditions, prior to processing the request content, would have been a
 * status code other than a 2xx (Successful) or 412 (Precondition
 * Failed)", Section 13.2.1); takes_method() takes an action as there when
 * its resource is, so a POST to an action a resource that is there does
 * not have, with a condition that is false, is 412, and 404 without
 * (cxl-fmd's simplification; not so on a Connection, whose action has to
 * be the one it has). So is a request refused for the state its resource
 * is in (a DELETE of a Connection being bound, 503 without). A GET is not
 * checked, and is never 304: a conditional GET is "If supported by the
 * service" (DSP0266 1.25.0 Section 7.2.1), and cxl-fmd answers it as one
 * without, where RFC 9110 Section 13.1.2 has an origin server evaluate
 * If-None-Match on it. The 412 is "Precondition check, such as
 * check of the OData-Version, If-Match, or If-None-Match header, failed."
 * (DSP0266 Table 14), its message GeneralError: Base PreconditionFailed
 * "shall only be used in responses for deep operations, since HTTP status
 * code 412 is typically used for this" (Base.1.24.0.json). Returns true,
 * the answer sent and *@result what sending it gave, if the request is
 * answered so.
 */
static bool send_precondition_failed(struct fmd_ctx *ctx,
				     struct MHD_Connection *conn,
				     const char *method, const char *url,
				     enum MHD_Result *result)
{
	struct precondition match = { .name = "If-Match" };
	struct precondition none = { .name = "If-None-Match" };
	char etag[FMD_ETAG_LEN];
	const char *msg;
	bool exists;

	/* whether either is there, before anything is looked up for them */
	MHD_get_connection_values(conn, MHD_HEADER_KIND, count_precondition, &match);
	MHD_get_connection_values(conn, MHD_HEADER_KIND, count_precondition, &none);
	if (!match.lines && !none.lines)
		return false;
	/* not read: the request is answered for that, 503 */
	if (!connection_read(ctx, method, url))
		return false;
	if (!takes_method(ctx, method, url))
		return false;
	exists = precondition_target(ctx, url, etag, sizeof(etag));
	if (etag[0]) {
		match = (struct precondition){ .name = "If-Match", .etag = etag };
		none = (struct precondition){ .name = "If-None-Match", .etag = etag };
		MHD_get_connection_values(conn, MHD_HEADER_KIND, count_precondition, &match);
		MHD_get_connection_values(conn, MHD_HEADER_KIND, count_precondition, &none);
	}
	if (match.lines && !(precondition_star(&match) ? exists :
			     !match.other && match.strong))
		msg = !exists ?
			"The If-Match condition is false: an action has no current "
			"representation. Nothing was done" :
		      !precondition_star(&match) &&
		      (match.other || !match.tags) ?
			"The If-Match condition is false: its value is neither * "
			"nor a list of entity tags. Nothing was done" :
		      etag[0] ?
			"The If-Match condition is false: none of its entity tags "
			"is the one the resource has now. Nothing was done" :
			"The If-Match condition is false: the resource has no "
			"entity tag, so none matches. Nothing was done";
	else if (none.lines && (precondition_star(&none) ? exists :
				!none.other && none.weak))
		msg = precondition_star(&none) ?
			"The If-None-Match condition is false: the resource has a "
			"current representation. Nothing was done" :
			"The If-None-Match condition is false: one of its entity "
			"tags is the one the resource has now. Nothing was done";
	else
		return false;
	*result = send_error(conn, MHD_HTTP_PRECONDITION_FAILED, msg,
			     RF_GENERAL("Resubmit the request without the If-Match or "
					"If-None-Match condition that is false, or with "
					"the entity tag a GET of the resource gives: "
					"only a Connection and a MemoryExtent have one, "
					"and If-Match: * holds only for a resource that "
					"is there."));
	return true;
}

/*
 * Handle POST request
 */
static enum MHD_Result handle_request_post(struct fmd_ctx *ctx,
					   struct MHD_Connection *conn,
					   const char *url,
					   const char *body,
					   size_t body_size)
{
	const char *params[ROUTE_PARAMS] = {0};
	char *norm_url;
	int rc;

	fmd_dbg(ctx, "POST %s (%zu bytes body)", url, body_size);

	norm_url = normalize_url(url);
	if (!norm_url)
		return send_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
				  "Memory allocation failed",
				  RF_MSG(FMD_RF_INTERNAL_ERROR));

	/*
	 * LogService.ClearLog: the records cxl-fmd keeps. The component's
	 * own logs were cleared as they were read.
	 */
	if (match_route("/redfish/v1/Chassis/{id}/PCIeDevices/{dev}/CXLLogicalDevices/{ld}/DeviceLog/Actions/LogService.ClearLog",
			norm_url, params, ROUTE_PARAMS)) {
		rc = fmd_redfish_ld_log_clear(ctx, params[0], params[1], params[2]);
		free_params(params, ROUTE_PARAMS);
		free(norm_url);
		if (rc)
			return send_not_found(conn, url, "Log service not found");
		return send_no_content(conn);
	}

	if (match_route("/redfish/v1/Chassis/{id}/LogServices/{log}/Actions/LogService.ClearLog",
			norm_url, params, ROUTE_PARAMS)) {
		rc = fmd_redfish_switch_log_clear(ctx, params[0], params[1]);
		free_params(params, ROUTE_PARAMS);
		free(norm_url);
		if (rc)
			return send_not_found(conn, url, "Log service not found");
		return send_no_content(conn);
	}

	/* POST /redfish/v1/Chassis/{id}/Memory/{mem}/Actions/Memory.ScanMedia */
	if (match_route("/redfish/v1/Chassis/{id}/Memory/{mem}/Actions/Memory.ScanMedia",
			norm_url, params, ROUTE_PARAMS)) {
		rc = fmd_redfish_action_scan_media(ctx, params[0], params[1],
						   body, body_size);
		free_params(params, ROUTE_PARAMS);
		free(norm_url);

		if (rc == 0)
			return send_json_response(conn, MHD_HTTP_OK, NULL);
		if (rc == FMD_MCTP_RESTRICTED)
			return send_mctp_restricted(conn);
		if (rc == FMD_BOUND)
			return send_ld_bound(conn);
		if (rc == FMD_BOUND_UNREAD)
			return send_chunk_unread(conn);
		if (rc == FMD_BOUND_INCOMPLETE)
			return send_chunk_incomplete(conn);
		return send_bad_body(conn, body, body_size, "Action failed",
				     RF_GENERAL(FMD_RES_CORRECT));
	}

	/*
	 * POST .../Memory/{mem}/Actions/Memory.{action}: the deprecated
	 * aliases of the CXLLogicalDevice security actions
	 */
	if (match_route("/redfish/v1/Chassis/{id}/Memory/{mem}/Actions/{action}",
			norm_url, params, ROUTE_PARAMS)) {
		static const char prefix[] = "Memory.";
		const char *action = params[2];
		const char *msg = NULL;

		rc = -ENOENT;
		if (action && !strncmp(action, prefix, strlen(prefix))) {
			action += strlen(prefix);
			if (!strcmp(action, "SetPassphrase"))
				rc = fmd_redfish_action_set_passphrase(ctx, params[0], params[1],
								       body, body_size, &msg);
			else if (!strcmp(action, "SetMasterPassphrase"))
				rc = fmd_redfish_action_set_master_passphrase(ctx, params[0],
						params[1], body, body_size, &msg);
			else if (!strcmp(action, "DisablePassphrase"))
				rc = fmd_redfish_action_disable_passphrase(ctx, params[0],
						params[1], body, body_size, &msg);
			else if (!strcmp(action, "DisableMasterPassphrase"))
				rc = fmd_redfish_action_disable_master_passphrase(ctx, params[0],
						params[1], body, body_size, &msg);
			else if (!strcmp(action, "FreezeSecurityState"))
				rc = fmd_redfish_action_freeze_security_state(ctx, params[0],
						params[1], &msg);
			else if (!strcmp(action, "SecureEraseUnit"))
				rc = fmd_redfish_action_secure_erase_unit(ctx, params[0],
						params[1], body, body_size, &msg);
		}
		free_params(params, ROUTE_PARAMS);
		free(norm_url);
		return send_security_result(conn, rc, msg, url, action_of(url),
					    body, body_size);
	}

	/* POST /redfish/v1/Fabrics/{fab}/Switches/{sw}/Ports/{port}/Actions/Port.ResetPPB */
	if (match_route("/redfish/v1/Fabrics/{fab}/Switches/{sw}/Ports/{port}/Actions/Port.ResetPPB",
			norm_url, params, ROUTE_PARAMS)) {
		rc = fmd_redfish_action_reset_ppb(ctx, params[1], params[2]);
		free_params(params, ROUTE_PARAMS);
		free(norm_url);

		if (rc == 0)
			return send_json_response(conn, MHD_HTTP_OK, NULL);
		if (rc == FMD_BOUND)
			return send_error(conn, MHD_HTTP_CONFLICT,
					  "A vPPB is bound to the port, or is Busy, and the port is not an MLD port: Physical Port Control is for unbound ports and MLD ports (CXL r4.0 Section 7.6.7.1.3); nothing was sent",
					  fmd_redfish_message(FMD_RF_RESOURCE_IN_USE,
						"Delete the Connection that binds the port, "
						"or wait for the switch's vPPB to be unbound "
						"or no longer Busy, and resubmit the request.",
						NULL, 0));
		if (rc == FMD_BOUND_UNREAD)
			return send_error(conn, MHD_HTTP_SERVICE_UNAVAILABLE,
					  "A Virtual CXL Switch that could bind the port could not be read: nothing was sent; try again",
					  fmd_redfish_message(FMD_RF_RESOURCE_IN_USE,
							      FMD_RES_UNREAD, NULL, 0));
		if (rc == FMD_BOUND_INCOMPLETE)
			return send_error(conn, MHD_HTTP_CONFLICT,
					  "Whether a vPPB is bound to the port cannot be seen: the switch is not read whole (more than 8 Virtual CXL Switches, or more than 32 vPPBs in one); nothing was sent",
					  RF_GENERAL("This service does not reset a port a "
						     "binding it cannot see may hold: manage "
						     "this port otherwise."));
		if (rc == -2)
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "Reset PPB is offered only on a downstream port",
					  fmd_redfish_message(FMD_RF_ACTION_NOT_SUPPORTED,
							      NULL, NULL, 1, action_of(url)));
		return send_error(conn, MHD_HTTP_BAD_REQUEST, "Action failed",
				  RF_GENERAL(FMD_RES_FAILED));
	}

	/* POST .../CXLLogicalDevices/{ld}/Actions/CXLLogicalDevice.DynamicCapacityAdd */
	if (match_route("/redfish/v1/Chassis/{id}/PCIeDevices/{dev}/CXLLogicalDevices/{ld}/Actions/CXLLogicalDevice.DynamicCapacityAdd",
			norm_url, params, ROUTE_PARAMS)) {
		const char *msg = NULL;
		json_t *task = NULL;

		rc = fmd_redfish_action_dc_add(ctx, params[0], params[1], params[2],
					       body, body_size, &msg, &task);
		free_params(params, ROUTE_PARAMS);
		free(norm_url);

		if (rc == FMD_OP_STARTED)
			return send_task_started(conn, task);
		if (rc == FMD_JOURNAL_UNAVAILABLE)
			return send_journal_unavailable(conn);
		return send_errno(ctx, conn, rc, msg, url, action_of(url),
				  body, body_size);
	}

	/* POST .../CXLLogicalDevices/{ld}/Actions/CXLLogicalDevice.DynamicCapacityRelease */
	if (match_route("/redfish/v1/Chassis/{id}/PCIeDevices/{dev}/CXLLogicalDevices/{ld}/Actions/CXLLogicalDevice.DynamicCapacityRelease",
			norm_url, params, ROUTE_PARAMS)) {
		const char *msg = NULL;
		json_t *task = NULL;

		rc = fmd_redfish_action_dc_release(ctx, params[0], params[1], params[2],
						   body, body_size, &msg, &task);
		free_params(params, ROUTE_PARAMS);
		free(norm_url);

		if (rc == FMD_OP_STARTED)
			return send_task_started(conn, task);
		if (rc == FMD_JOURNAL_UNAVAILABLE)
			return send_journal_unavailable(conn);
		return send_errno(ctx, conn, rc, msg, url, action_of(url),
				  body, body_size);
	}

	/*
	 * POST .../CXLLogicalDevices/{ld}/Actions/CXLLogicalDevice.{action}:
	 * the security actions (DSP0288 1.4.0 Table 1). The DC actions are
	 * matched above.
	 */
	if (match_route("/redfish/v1/Chassis/{id}/PCIeDevices/{dev}/CXLLogicalDevices/{ld}/Actions/{action}",
			norm_url, params, ROUTE_PARAMS)) {
		static const char prefix[] = "CXLLogicalDevice.";
		const char *msg = NULL;

		rc = -ENOENT;
		if (params[3] && !strncmp(params[3], prefix, strlen(prefix)))
			rc = fmd_redfish_ld_security_action(ctx, params[0], params[1],
							    params[2], params[3] + strlen(prefix),
							    body, body_size, &msg);
		free_params(params, ROUTE_PARAMS);
		free(norm_url);
		return send_security_result(conn, rc, msg, url, action_of(url),
					    body, body_size);
	}

	/* POST .../PCIeDevices/{dev}/Actions/PCIeDevice.CXLReferenceDCMemory */
	if (match_route("/redfish/v1/Chassis/{id}/PCIeDevices/{dev}/Actions/PCIeDevice.CXLReferenceDCMemory",
			norm_url, params, ROUTE_PARAMS)) {
		const char *msg = NULL;

		rc = fmd_redfish_action_dc_reference(ctx, params[0], params[1],
						     body, body_size, &msg);
		free_params(params, ROUTE_PARAMS);
		free(norm_url);

		if (rc == FMD_DC_ACCEPTED_STALE)
			return send_dc_accepted_stale(conn, msg);
		if (rc == 0)
			return send_json_response(conn, MHD_HTTP_OK, NULL);
		return send_errno(ctx, conn, rc, msg, url, action_of(url),
				  body, body_size);
	}

	/* POST /redfish/v1/Chassis/{id}/MemoryDomains/{dom}/MemoryChunks - create chunk */
	if (match_route("/redfish/v1/Chassis/{id}/MemoryDomains/{dom}/MemoryChunks",
			norm_url, params, ROUTE_PARAMS)) {
		json_t *response = NULL;
		char location[512];

		rc = fmd_redfish_post_memory_chunk(ctx, params[0], params[1],
						   body, body_size, &response);

		/* made: 201, and where it is */
		if (rc == 0 && response) {
			odata_id_location(response, location, sizeof(location));

			free_params(params, ROUTE_PARAMS);
			free(norm_url);
			return send_json_response_with_location(conn, MHD_HTTP_CREATED,
								response, location);
		}

		free_params(params, ROUTE_PARAMS);
		free(norm_url);

		if (rc == -1)
			return send_not_found(conn, url, "Chassis or MemoryDomain not found");
		if (rc == FMD_JOURNAL_UNAVAILABLE)
			return send_journal_unavailable(conn);
		if (rc == FMD_MCTP_RESTRICTED)
			return send_mctp_restricted(conn);
		if (rc == -2)
			return send_bad_body(conn, body, body_size,
					     "Invalid request body - MemoryChunkSizeMiB required",
					     fmd_redfish_message(FMD_RF_PROPERTY_MISSING, NULL,
								 "/MemoryChunkSizeMiB", 1,
								 "MemoryChunkSizeMiB"));
		if (rc == -3) {
			/* the domain: the collection's parent */
			char domain[512];
			char *slash;

			snprintf(domain, sizeof(domain), "%s", url);
			slash = strstr(domain, "/MemoryChunks");
			if (slash)
				*slash = '\0';
			return send_error(conn, MHD_HTTP_CONFLICT,
					  "Insufficient capacity in memory domain",
					  fmd_redfish_message(FMD_RF_RESOURCE_EXHAUSTION,
							      NULL, NULL, 1, domain));
		}
		if (rc == -4)
			return send_error(conn, MHD_HTTP_CONFLICT,
					  "Address range overlaps with existing chunk, or no free range of that size",
					  RF_GENERAL("Choose an AddressRangeOffsetMiB and a size "
						     "that no chunk of the domain overlaps, and "
						     "resubmit the request."));
		if (rc == -6)
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "The device cannot be given that size",
					  RF_PROPERTY("MemoryChunkSizeMiB"));
		if (rc == -8)
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "AddressRangeType must be PMEM or Volatile",
					  RF_PROPERTY("AddressRangeType"));
		if (rc == -9)
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "AddressRangeOffsetMiB must be an integer from 0 to the domain's MemorySizeMiB less the chunk's size",
					  RF_PROPERTY("AddressRangeOffsetMiB"));
		if (rc == -10)
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "A size or offset in MiB must be an integer from 0 to 17592186044415, and MemoryChunkSizeMiB greater than 0",
					  RF_GENERAL(FMD_RES_CORRECT));
		if (rc == -7)
			return send_error(conn, MHD_HTTP_CONFLICT,
					  "A binding exposes the logical device: a Connection, or a vPPB the switch reads bound to it, or Busy; nothing was sent",
					  fmd_redfish_message(FMD_RF_RESOURCE_IN_USE,
						"Delete the Connection that binds the logical "
						"device, or wait for the switch's vPPB to be "
						"unbound or no longer Busy, and resubmit the "
						"request.", NULL, 0));
		if (rc == -11)
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "Name exactly one LD of the device: InterleaveSets[0].Memory as the URI of its Memory, or Links.CXLLogicalDevices[0] as the URI of its CXLLogicalDevice",
					  RF_GENERAL(FMD_RES_CORRECT));
		if (rc == -12)
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "An InterleaveSets entry sets no OffsetMiB, RegionId or MemoryLevel, and its SizeMiB is MemoryChunkSizeMiB",
					  RF_PROPERTY("InterleaveSets"));
		if (rc == -13)
			return send_error(conn, MHD_HTTP_NOT_IMPLEMENTED,
					  "No LD Pool CCI of the Multi-Headed device is known: its allocations cannot be changed",
					  RF_GENERAL(FMD_RES_UNSUPPORTED));
		if (rc == -15)
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "Name the AddressRangeType: the memory of the device is not all of one type, or its type is not known",
					  fmd_redfish_message(FMD_RF_PROPERTY_MISSING, NULL,
							      "/AddressRangeType", 1,
							      "AddressRangeType"));
		if (rc == -16)
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "The device or LD has no memory of that AddressRangeType, and cannot be partitioned to have it",
					  RF_PROPERTY("AddressRangeType"));
		if (rc == -14)
			return send_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
					  "Outcome unknown: Set LD Allocations may or may not have been carried out, and the allocation could not be read back. The chunk is kept, and no chunk of the device is changed until the allocation is read: check the logical device before sending this again",
					  RF_GENERAL(FMD_RES_OUTCOME_UNKNOWN));
		if (rc == -17)
			return send_chunk_unread(conn);
		if (rc == -18)
			return send_chunk_incomplete(conn);
		if (rc == -19)
			return send_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
					  "Outcome unknown: Set Partition Info may or may not have been carried out, and the partition could not be read back. The chunk is kept, staged, and no chunk that changes the partition is created or deleted until the partition is read: check the device's Memory before sending this again",
					  RF_GENERAL(FMD_RES_OUTCOME_UNKNOWN));
		return send_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
				  "Failed to create memory chunk", RF_GENERAL(FMD_RES_FAILED));
	}

	/*
	 * POST .../Connections/{conn}/Actions/Oem/Cxl.ForceUnbind: unbind
	 * with Simulate Surprise Hot-Remove (cxl-fmd's Oem action). The body,
	 * if any, is not read: the action has no parameters.
	 */
	if (match_route("/redfish/v1/Fabrics/{id}/Connections/{conn}/Actions/Oem/Cxl.ForceUnbind",
			norm_url, params, ROUTE_PARAMS)) {
		json_t *task = NULL;

		rc = fmd_redfish_action_force_unbind(ctx, params[0], params[1], &task);
		free_params(params, ROUTE_PARAMS);
		free(norm_url);

		if (rc == FMD_OP_STARTED && task)
			return send_task_started(conn, task);
		json_decref(task);
		if (rc == 0)
			return send_no_content(conn);
		if (rc == FMD_JOURNAL_UNAVAILABLE)
			return send_journal_unavailable(conn);
		if (rc <= -10 && rc >= -13)
			return send_unbind_pbr_refused(conn, rc);
		if (rc == -1)
			return send_not_found(conn, url, "Connection not found");
		if (rc == -3)
			return send_error(conn, MHD_HTTP_SERVICE_UNAVAILABLE,
					  "The switch is carrying out another operation; try again",
					  fmd_redfish_message(FMD_RF_RESOURCE_IN_USE,
							      FMD_RES_RETRY, NULL, 0));
		if (rc == -7)
			return send_vppb_failure(conn, FMD_TASK_UNBIND, -ESTALE);
		if (rc == -4)
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "ForceUnbind is offered only on a switch-attached connection",
					  fmd_redfish_message(FMD_RF_ACTION_NOT_SUPPORTED,
							      NULL, NULL, 1, action_of(url)));
		if (rc == -5)
			return send_error(conn, MHD_HTTP_NOT_IMPLEMENTED,
					  "The switch does not support Unbind vPPB (Unsupported)",
					  fmd_redfish_message(FMD_RF_ACTION_NOT_SUPPORTED,
							      NULL, NULL, 1, action_of(url)));
		if (rc == -6)
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "The switch refused the unbind as Invalid Input",
					  RF_GENERAL(FMD_RES_REFUSED));
		if (rc == -8)
			return send_vppb_failure(conn, FMD_TASK_UNBIND, -EREMOTEIO);
		if (rc == -9)
			return send_vppb_failure(conn, FMD_TASK_UNBIND, -ENOMEM);
		return send_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
				  "Failed to unbind the connection", RF_GENERAL(FMD_RES_FAILED));
	}

	/*
	 * POST .../VPPBs/{vppb}/Actions/Oem/Cxl.BindPID or Cxl.UnbindPID:
	 * a PID binding of a vDSP of a Host ES VCS (cxl-fmd's Oem actions,
	 * src/pid_bind.c)
	 */
	if (match_route("/redfish/v1/Fabrics/{id}/Switches/{sw}/VCSs/{vcs}/VPPBs/{vppb}/Actions/Oem/Cxl.BindPID",
			norm_url, params, ROUTE_PARAMS) ||
	    match_route("/redfish/v1/Fabrics/{id}/Switches/{sw}/VCSs/{vcs}/VPPBs/{vppb}/Actions/Oem/Cxl.UnbindPID",
			norm_url, params, ROUTE_PARAMS)) {
		bool bind = !strcmp(action_of(norm_url), "Cxl.BindPID");
		const char *prop = NULL;
		json_t *task = NULL;
		char why[512], msg[600];

		rc = fmd_redfish_action_pid(ctx, bind, params[0], params[1],
					    params[2], params[3], body, body_size,
					    &task, &prop, why, sizeof(why));
		free_params(params, ROUTE_PARAMS);
		free(norm_url);

		if (rc == FMD_OP_STARTED && task)
			return send_task_started(conn, task);
		json_decref(task);
		switch (rc) {
		case FMD_JOURNAL_UNAVAILABLE:
			return send_journal_unavailable(conn);
		case -ENOENT:
			return send_not_found(conn, url, "vPPB not found");
		case -EPERM:
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "BindPID and UnbindPID are offered only on a vDSP of a Host ES VCS of a PBR switch this service manages, with --pbr-manage and a journal",
					  fmd_redfish_message(FMD_RF_ACTION_NOT_SUPPORTED,
							      NULL, NULL, 1, action_of(url)));
		case -EBADMSG:
			return send_bad_body(conn, body, body_size,
					     "The request body is not a JSON object",
					     RF_MSG(FMD_RF_MALFORMED_JSON));
		case -ENODATA:
			snprintf(msg, sizeof(msg), "/%s", prop);
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "A required parameter of BindPID is missing",
					  fmd_redfish_message(FMD_RF_PROPERTY_MISSING, NULL,
							      msg, 1, prop));
		case -EDOM:
			snprintf(msg, sizeof(msg), "/%s", prop);
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  !strcmp(prop, "DownstreamVCS") ?
					  "DownstreamVCS is not a Virtual CXL Switch of this fabric" :
					  "A parameter of BindPID is out of its range",
					  fmd_redfish_message(FMD_RF_PROPERTY_VALUE_ERROR,
							      NULL, msg, 1, prop));
		case -EINVAL:
			snprintf(msg, sizeof(msg), "The PID binding cannot be made: %s", why);
			return send_error(conn, MHD_HTTP_BAD_REQUEST, msg,
					  RF_GENERAL("Bind the vDSP to a Downstream ES VCS that is unbound, of another PBR switch this service manages, reached from the vDSP's switch; unbind only a vDSP bound to one."));
		case -EBUSY:
			return send_error(conn, MHD_HTTP_CONFLICT,
					  "A PID binding of the vPPB or of the Downstream ES VCS is under way",
					  fmd_redfish_message(FMD_RF_RESOURCE_IN_USE,
							      FMD_RES_RETRY, NULL, 0));
		case -EAGAIN:
			snprintf(msg, sizeof(msg), "The switch cannot carry out the PID binding now: %s", why);
			return send_error(conn, MHD_HTTP_SERVICE_UNAVAILABLE, msg,
					  fmd_redfish_message(FMD_RF_RESOURCE_IN_USE,
							      FMD_RES_RETRY, NULL, 0));
		case -EOPNOTSUPP:
			return send_error(conn, MHD_HTTP_NOT_IMPLEMENTED,
					  "The switch does not support Configure PID Binding (Unsupported)",
					  fmd_redfish_message(FMD_RF_ACTION_NOT_SUPPORTED,
							      NULL, NULL, 1, action_of(url)));
		case -EPROTO:
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "The switch refused Configure PID Binding as Invalid Input",
					  RF_GENERAL(FMD_RES_REFUSED));
		}
		snprintf(msg, sizeof(msg), "Failed to configure the PID binding%s%s",
			 why[0] ? ": " : "", why);
		return send_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR, msg,
				  RF_GENERAL(FMD_RES_FAILED));
	}

	/* POST /redfish/v1/Fabrics/{id}/Connections - create connection */
	if (match_route("/redfish/v1/Fabrics/{id}/Connections", norm_url, params, ROUTE_PARAMS)) {
		json_t *response = NULL;
		char location[512];

		rc = fmd_redfish_post_connection(ctx, params[0], body, body_size, &response);

		/*
		 * The switch is binding in the background: 202 Accepted, the
		 * task, and where to ask how it went.
		 */
		if (rc == FMD_OP_STARTED && response) {
			free_params(params, ROUTE_PARAMS);
			free(norm_url);
			return send_task_started(conn, response);
		}

		/* made now (201), or there already (200): where it is */
		if ((rc == 0 || rc == FMD_CONN_EXISTS) && response) {
			odata_id_location(response, location, sizeof(location));

			free_params(params, ROUTE_PARAMS);
			free(norm_url);
			return send_json_response_with_location(conn,
				rc == 0 ? MHD_HTTP_CREATED : MHD_HTTP_OK, response, location);
		}
		json_decref(response);

		free_params(params, ROUTE_PARAMS);
		free(norm_url);

		if (rc == -1)
			return send_not_found(conn, url, "Fabric not found");
		if (rc == FMD_JOURNAL_UNAVAILABLE)
			return send_journal_unavailable(conn);
		if (rc == -2)
			return send_bad_body(conn, body, body_size, "Invalid request body",
					     RF_GENERAL(FMD_RES_CORRECT));
		if (rc == -3)
			return send_error(conn, MHD_HTTP_NOT_FOUND,
					  "Host system (initiator) not found",
					  RF_PROPERTY_AT("InitiatorEndpoints",
							 "/Links/InitiatorEndpoints"));
		if (rc == -4)
			return send_error(conn, MHD_HTTP_NOT_FOUND,
					  "Target device not found",
					  RF_PROPERTY_AT("TargetEndpoints",
							 "/Links/TargetEndpoints"));
		if (rc == -5)
			return send_error(conn, MHD_HTTP_NOT_FOUND,
					  "Memory chunk not found",
					  RF_PROPERTY("MemoryChunkInfo"));
		if (rc == -8)
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "The host is not attached to that device or head: it cannot reach this memory",
					  RF_GENERAL(FMD_RES_CORRECT));
		if (rc == -11)
			return send_vppb_failure(conn, FMD_TASK_BIND, -EAGAIN);
		if (rc == -26)
			return send_vppb_failure(conn, FMD_TASK_BIND, -ESTALE);
		if (rc == -27)
			return send_error(conn, MHD_HTTP_CONFLICT,
					  "This service does not read the host's Virtual CXL Switch whole (more than 32 vPPBs, or past the 8 VCSs it reads): a binding past them would not be seen",
					  RF_GENERAL(FMD_RES_INCOMPLETE));
		if (rc == -28)
			return send_error(conn, MHD_HTTP_CONFLICT,
					  "What the logical device's head presents, an SLD or an MLD, is not known: the device's LD Map, or its heads' port numbers, could not be read whole (CXL r4.0 Section 2.5)",
					  RF_GENERAL(FMD_RES_HEAD_UNKNOWN));
		if (rc == -12)
			return send_error(conn, MHD_HTTP_CONFLICT,
					  "The host's Virtual CXL Switch has no unbound vPPB",
					  RF_GENERAL("Delete a Connection of the host, and "
						     "resubmit the request."));
		if (rc == -16)
			return send_error(conn, MHD_HTTP_CONFLICT,
					  "The host's connection to the target is being unbound",
					  RF_MSG(FMD_RF_RESOURCE_IN_USE));
		if (rc == -17)
			return send_vppb_failure(conn, FMD_TASK_BIND, -EOPNOTSUPP);
		if (rc == -18)
			return send_vppb_failure(conn, FMD_TASK_BIND, -EPROTO);
		if (rc == -38)
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "MemoryChunkInfo names some of the target's chunks and not all: a binding gives the whole of it",
					  RF_PROPERTY("MemoryChunkInfo"));
		if (rc == -19)
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "The memory chunks are on more than one logical device",
					  RF_PROPERTY("MemoryChunkInfo"));
		if (rc == -20)
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "AccessCapabilities can only be Read and Write: a binding gives the whole of its target",
					  RF_PROPERTY_AT("AccessCapabilities",
							 "/MemoryChunkInfo"));
		if (rc == -24)
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "VolumeInfo is not supported: a binding gives memory, and this service has no Volume",
					  RF_PROPERTY("VolumeInfo"));
		if (rc == -25)
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "AccessState can only be Optimized: what a binding is once it is made",
					  RF_PROPERTY_AT("AccessState",
							 "/MemoryChunkInfo"));
		if (rc == -21)
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "A link is not the URI of an Endpoint or a MemoryChunk as this service serves it",
					  RF_GENERAL(FMD_RES_CORRECT));
		if (rc == -22)
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "InitiatorEndpointGroups and TargetEndpointGroups are not supported: name InitiatorEndpoints and TargetEndpoints",
					  RF_GENERAL(FMD_RES_CORRECT));
		if (rc == -23)
			return send_error(conn, MHD_HTTP_CONFLICT,
					  "The memory chunk is staged: the partition change it waits for, its addition or its removal, takes effect at the device's next reset",
					  fmd_redfish_message(FMD_RF_RESOURCE_IN_USE,
						"Resubmit the request once the device has been "
						"reset.", NULL, 0));
		if (rc == -13)
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "The memory chunk names no logical device that the device's port can bind",
					  RF_PROPERTY("MemoryChunkInfo"));
		if (rc == -14)
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "The head presents an MLD: which pool LD each of its LD-IDs is, is not known (CXL r4.0 Section 2.5.1)",
					  RF_GENERAL(FMD_RES_UNSUPPORTED));
		if (rc == -15)
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "The memory chunk is not on the target",
					  RF_PROPERTY("MemoryChunkInfo"));
		if (rc == -10)
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "The host and the device are not on the same switch",
					  RF_GENERAL(FMD_RES_CORRECT));
		if (rc == -9)
			return send_error(conn, MHD_HTTP_CONFLICT,
					  "The device or logical device is bound, or being bound, to another vPPB",
					  RF_MSG(FMD_RF_RESOURCE_IN_USE));
		if (rc == -29)
			return send_vppb_failure(conn, FMD_TASK_BIND, -EREMOTEIO);
		if (rc == -30)
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "The device is on a Downstream ES, a PBR switch other than the host's: this service binds there only under --pbr-manage, with an operation journal (--state-dir)",
					  RF_GENERAL("Start the service with --pbr-manage and --state-dir to bind devices on the switches of a PBR fabric."));
		if (rc == -31)
			return send_error(conn, MHD_HTTP_CONFLICT,
					  "The device's switch is a PBR switch that is not this service's: another fabric manager's, or one with none (CXL r4.0 Section 7.7.12.2)",
					  RF_GENERAL("None: only the primary fabric manager of a PBR switch binds its vPPBs."));
		if (rc == -32)
			return send_error(conn, MHD_HTTP_SERVICE_UNAVAILABLE,
					  "The device's switch, behind another, is not where its path leads: nothing is sent to it until a re-scan finds it again",
					  fmd_redfish_message(FMD_RF_RESOURCE_IN_USE,
							      FMD_RES_RETRY, NULL, 0));
		if (rc == -33)
			return send_error(conn, MHD_HTTP_CONFLICT,
					  "The device's switch is not read whole as a PBR switch (Oem.Cxl.PBR Incomplete): what its Virtual CXL Switches are bound to is not known",
					  RF_GENERAL(FMD_RES_UNSUPPORTED));
		if (rc == -34)
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "The host is not on the device's switch, and no Downstream ES VCS of that switch is bound by PID to the host's VCS",
					  RF_GENERAL("Bind a vDSP of the host's Virtual CXL Switch to a Downstream ES VCS of the device's switch (#Cxl.BindPID), and resubmit the request."));
		if (rc == -36)
			return send_error(conn, MHD_HTTP_CONFLICT,
					  "The Downstream ES VCS of the device's switch that is bound to the host's VCS is being bound or unbound by PID",
					  fmd_redfish_message(FMD_RF_RESOURCE_IN_USE,
							      FMD_RES_RETRY, NULL, 0));
		if (rc == -37)
			return send_error(conn, MHD_HTTP_SERVICE_UNAVAILABLE,
					  "The Downstream ES VCS of the device's switch is bound to the host's VCS over an Inter-Switch Link that is down",
					  fmd_redfish_message(FMD_RF_RESOURCE_IN_USE,
							      FMD_RES_RETRY, NULL, 0));
		if (rc == -35)
			return send_error(conn, MHD_HTTP_CONFLICT,
					  "Two or more Downstream ES VCSs of the device's switch are bound by PID to the host's VCS: which one the device is to be bound in is not said",
					  RF_GENERAL("Unbind all but one of the host's vDSPs bound to the device's switch (#Cxl.UnbindPID), and resubmit the request."));
		if (rc == -6)
			return send_vppb_failure(conn, FMD_TASK_BIND, -ENOMEM);
		return send_vppb_failure(conn, FMD_TASK_BIND, -EIO);
	}

	free(norm_url);
	return send_method_not_allowed(ctx, conn, "POST", url);
}

/*
 * Handle PUT request
 */
static enum MHD_Result handle_request_put(struct fmd_ctx *ctx,
					  struct MHD_Connection *conn,
					  const char *url,
					  size_t body_size)
{
	fmd_dbg(ctx, "PUT %s (%zu bytes body)", url, body_size);

	/* no resource takes a PUT */
	return send_method_not_allowed(ctx, conn, "PUT", url);
}

/*
 * Handle PATCH request
 */
static enum MHD_Result handle_request_patch(struct fmd_ctx *ctx,
					    struct MHD_Connection *conn,
					    const char *url,
					    const char *body,
					    size_t body_size)
{
	const char *params[ROUTE_PARAMS] = {0};
	char *norm_url;
	int rc;

	fmd_dbg(ctx, "PATCH %s (%zu bytes body)", url, body_size);

	norm_url = normalize_url(url);
	if (!norm_url)
		return send_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
				  "Memory allocation failed",
				  RF_MSG(FMD_RF_INTERNAL_ERROR));

	/*
	 * PATCH of a Connection: everything in it is what the switch says
	 * (cxl-fmd's choice, though Connection_v1 lets a service update it).
	 */
	if (match_route("/redfish/v1/Fabrics/{id}/Connections/{conn}", norm_url, params, ROUTE_PARAMS)) {
		char allow[64];

		free_params(params, ROUTE_PARAMS);
		if (!route_exists(ctx, norm_url)) {
			free(norm_url);
			return send_not_found(conn, url, "Resource not found");
		}
		allow_header(ctx, norm_url, allow, sizeof(allow));
		free(norm_url);
		return send_error_allow(conn, MHD_HTTP_METHOD_NOT_ALLOWED,
					"A Connection is the switch's binding: POST and DELETE change it",
					allow);
	}

	/* PATCH /redfish/v1/Chassis/{id}/PCIeDevices/{dev} */
	if (match_route("/redfish/v1/Chassis/{id}/PCIeDevices/{dev}", norm_url, params, ROUTE_PARAMS)) {
		rc = fmd_redfish_patch_pcie_device(ctx, params[0], params[1], body, body_size);
		free_params(params, ROUTE_PARAMS);
		free(norm_url);

		if (rc == 0)
			return send_json_response(conn, MHD_HTTP_OK, NULL);
		if (rc == -1)
			return send_not_found(conn, url, "Resource not found");
		if (rc == -2)
			return send_bad_body(conn, body, body_size, "Invalid request body",
					     RF_PROPERTY_AT("Timestamp",
							    "/CXLDevice/Timestamp"));
		if (rc == -4)
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "The device cannot be reached: an SLD on a switch port",
					  RF_GENERAL(FMD_RES_UNSUPPORTED));
		return send_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR, "CCI command failed",
				  RF_GENERAL(FMD_RES_FAILED));
	}

	/* PATCH /redfish/v1/Chassis/{id}/Memory/{mem} */
	if (match_route("/redfish/v1/Chassis/{id}/Memory/{mem}", norm_url, params, ROUTE_PARAMS)) {
		rc = fmd_redfish_patch_memory(ctx, params[0], params[1], body, body_size);
		free_params(params, ROUTE_PARAMS);
		free(norm_url);

		if (rc == 0)
			return send_json_response(conn, MHD_HTTP_OK, NULL);
		if (rc == -1)
			return send_not_found(conn, url, "Resource not found");
		if (rc == FMD_JOURNAL_UNAVAILABLE)
			return send_journal_unavailable(conn);
		if (rc == FMD_MCTP_RESTRICTED)
			return send_mctp_restricted(conn);
		if (rc == -2)
			return send_bad_body(conn, body, body_size,
					     "Invalid request body, or a capacity the device cannot be partitioned to",
					     RF_GENERAL(FMD_RES_CORRECT));
		if (rc == -4)
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "The device cannot be reached: an SLD on a switch port",
					  RF_GENERAL(FMD_RES_UNSUPPORTED));
		if (rc == -5)
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "The device has no partitionable capacity (Partition Alignment is 0)",
					  RF_GENERAL(FMD_RES_UNSUPPORTED));
		if (rc == -7)
			return send_error(conn, MHD_HTTP_CONFLICT,
					  "A binding exposes the logical device: a Connection, or a vPPB the switch reads bound to it, or Busy; nothing was sent",
					  fmd_redfish_message(FMD_RF_RESOURCE_IN_USE,
						"Delete the Connection that binds the logical "
						"device, or wait for the switch's vPPB to be "
						"unbound or no longer Busy, and resubmit the "
						"request.", NULL, 0));
		if (rc == -17)
			return send_chunk_unread(conn);
		if (rc == -18)
			return send_chunk_incomplete(conn);
		if (rc == -6)
			return send_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
					  "Outcome unknown: Set Partition Info may or may not have been carried out, and the partition could not be read back: read the Memory again before sending this again",
					  RF_GENERAL(FMD_RES_OUTCOME_UNKNOWN));
		return send_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR, "CCI command failed",
				  RF_GENERAL(FMD_RES_FAILED));
	}

	/* PATCH .../CXLLogicalDevices/{ld}/MemoryRegions/{region} - Set DC Region Config */
	if (match_route("/redfish/v1/Chassis/{id}/PCIeDevices/{dev}/CXLLogicalDevices/{ld}/MemoryRegions/{region}",
			norm_url, params, ROUTE_PARAMS)) {
		const char *msg = NULL;

		rc = fmd_redfish_patch_dc_memory_region(ctx, params[0], params[1], params[2],
							params[3], body, body_size, &msg);
		free_params(params, ROUTE_PARAMS);
		free(norm_url);

		if (rc == FMD_DC_ACCEPTED_STALE)
			return send_dc_accepted_stale(conn, msg);
		if (rc == 0)
			return send_json_response(conn, MHD_HTTP_OK, NULL);
		return send_errno(ctx, conn, rc, msg, url, NULL,
				  body, body_size);
	}

	free(norm_url);
	return send_method_not_allowed(ctx, conn, "PATCH", url);
}

/*
 * Handle DELETE request
 */
static enum MHD_Result handle_request_delete(struct fmd_ctx *ctx,
					     struct MHD_Connection *conn,
					     const char *url)
{
	const char *params[ROUTE_PARAMS] = {0};
	char *norm_url;
	int rc;

	fmd_dbg(ctx, "DELETE %s", url);

	norm_url = normalize_url(url);
	if (!norm_url)
		return send_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
				  "Memory allocation failed",
				  RF_MSG(FMD_RF_INTERNAL_ERROR));

	/*
	 * DELETE of a task monitor: cancels a task fmd_task_cancellable()
	 * takes (fmd_redfish_task_monitor_delete())
	 */
	if (match_route("/redfish/v1/TaskService/TaskMonitors/{task}", norm_url,
			params, ROUTE_PARAMS)) {
		rc = fmd_redfish_task_monitor_delete(ctx, params[0]);
		free_params(params, ROUTE_PARAMS);
		free(norm_url);
		if (rc == 204)
			return send_no_content(conn);
		if (rc == 404)
			return send_not_found(conn, url, "Task not found");
		return send_error_allow(conn, MHD_HTTP_METHOD_NOT_ALLOWED,
					"This task cannot be cancelled: the Allow header of its task monitor has DELETE when it can",
					"GET");
	}

	/* DELETE /redfish/v1/Chassis/{id}/MemoryDomains/{dom}/MemoryChunks/{chunk} */
	if (match_route("/redfish/v1/Chassis/{id}/MemoryDomains/{dom}/MemoryChunks/{chunk}",
			norm_url, params, ROUTE_PARAMS)) {
		rc = fmd_redfish_delete_memory_chunk(ctx, params[0], params[1],
						     params[2]);
		free_params(params, ROUTE_PARAMS);
		free(norm_url);

		if (rc == 0)
			return send_no_content(conn);
		if (rc == -1)
			return send_not_found(conn, url, "Memory chunk not found");
		if (rc == FMD_JOURNAL_UNAVAILABLE)
			return send_journal_unavailable(conn);
		if (rc == FMD_MCTP_RESTRICTED)
			return send_mctp_restricted(conn);
		if (rc == -2)
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "Chunk does not belong to specified domain",
					  fmd_redfish_message(FMD_RF_INVALID_URI, NULL,
							      NULL, 1, url));
		if (rc == -4)
			return send_error(conn, MHD_HTTP_BAD_REQUEST,
					  "The device cannot be given that partition",
					  RF_GENERAL(FMD_RES_UNSUPPORTED));
		if (rc == -5)
			return send_error(conn, MHD_HTTP_CONFLICT,
					  "A binding exposes the memory chunk: a Connection, or a vPPB the switch reads bound to its device, or Busy; nothing was sent",
					  fmd_redfish_message(FMD_RF_RESOURCE_IN_USE,
						"Delete the Connection that exposes the "
						"memory chunk, or wait for the switch's vPPB "
						"to be unbound or no longer Busy, and resubmit "
						"the request.", NULL, 0));
		if (rc == -6)
			return send_error(conn, MHD_HTTP_NOT_IMPLEMENTED,
					  "cxl-fmd cannot give back the allocation of this memory chunk",
					  RF_MSG(FMD_RF_RESOURCE_CANNOT_BE_DELETED));
		if (rc == -7)
			return send_error(conn, MHD_HTTP_CONFLICT,
					  "The logical device has less memory allocated than the chunk",
					  RF_GENERAL(FMD_RES_FAILED));
		if (rc == -8)
			return send_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
					  "Outcome unknown: Set LD Allocations may or may not have been carried out, and the allocation could not be read back. The chunk is kept, and no chunk of the device is changed until the allocation is read: check the logical device before sending this again",
					  RF_GENERAL(FMD_RES_OUTCOME_UNKNOWN));
		if (rc == -9)
			return send_chunk_unread(conn);
		if (rc == -10)
			return send_chunk_incomplete(conn);
		if (rc == -11)
			return send_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
					  "Outcome unknown: Set Partition Info may or may not have been carried out, and the partition could not be read back. The chunk is kept as it was until the partition is read, and no chunk that changes the partition is created or deleted until then; that read deletes the chunk if the device has the partition this asked for",
					  RF_GENERAL(FMD_RES_OUTCOME_UNKNOWN));
		return send_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
				  "Failed to delete memory chunk", RF_GENERAL(FMD_RES_FAILED));
	}

	/* DELETE /redfish/v1/Fabrics/{id}/Connections/{conn} */
	if (match_route("/redfish/v1/Fabrics/{id}/Connections/{conn}",
			norm_url, params, ROUTE_PARAMS)) {
		json_t *task = NULL;

		rc = fmd_redfish_delete_connection(ctx, params[0], params[1], &task);
		free_params(params, ROUTE_PARAMS);
		free(norm_url);

		/* the switch is unbinding in the background */
		if (rc == FMD_OP_STARTED && task)
			return send_task_started(conn, task);
		json_decref(task);
		if (rc == FMD_JOURNAL_UNAVAILABLE)
			return send_journal_unavailable(conn);
		if (rc <= -10 && rc >= -13)
			return send_unbind_pbr_refused(conn, rc);
		if (rc == -3)
			return send_vppb_failure(conn, FMD_TASK_UNBIND, -EAGAIN);
		if (rc == -7)
			return send_vppb_failure(conn, FMD_TASK_UNBIND, -ESTALE);

		if (rc == 0)
			return send_no_content(conn);
		if (rc == -1)
			return send_not_found(conn, url, "Connection not found");
		if (rc == -4)
			return send_error_allow(conn, MHD_HTTP_METHOD_NOT_ALLOWED,
						"A direct-attached connection has no vPPB to unbind",
						"GET");
		if (rc == -5)
			return send_vppb_failure(conn, FMD_TASK_UNBIND, -EOPNOTSUPP);
		if (rc == -6)
			return send_vppb_failure(conn, FMD_TASK_UNBIND, -EPROTO);
		if (rc == -8)
			return send_vppb_failure(conn, FMD_TASK_UNBIND, -EREMOTEIO);
		if (rc == -9)
			return send_vppb_failure(conn, FMD_TASK_UNBIND, -ENOMEM);
		return send_vppb_failure(conn, FMD_TASK_UNBIND, -EIO);
	}

	/* DELETE .../PCIeDevices/{dev}/MemoryExtents/{ext} - release the extent */
	if (match_route("/redfish/v1/Chassis/{id}/PCIeDevices/{dev}/MemoryExtents/{ext}",
			norm_url, params, ROUTE_PARAMS)) {
		const char *msg = NULL;
		json_t *task = NULL;

		rc = fmd_redfish_delete_dc_memory_extent(ctx, params[0], params[1],
							 params[2], &msg, &task);
		free_params(params, ROUTE_PARAMS);
		free(norm_url);

		if (rc == FMD_OP_STARTED)
			return send_task_started(conn, task);
		if (rc == FMD_JOURNAL_UNAVAILABLE)
			return send_journal_unavailable(conn);
		return send_errno(ctx, conn, rc, msg, url, NULL, NULL, 0);
	}

	free(norm_url);
	return send_method_not_allowed(ctx, conn, "DELETE", url);
}

/* How many query parameters of a request start with $; nothing allocated */
static enum MHD_Result count_dollar_param(void *cls, enum MHD_ValueKind kind,
					  const char *key, const char *value)
{
	size_t *n = cls;

	(void)kind;
	(void)value;
	if (key && key[0] == '$')
		(*n)++;
	return MHD_YES;
}

/* The query parameters of a request that start with $ */
static enum MHD_Result collect_dollar_param(void *cls, enum MHD_ValueKind kind,
					    const char *key, const char *value)
{
	json_t *found = cls;

	(void)kind;
	(void)value;
	if (key && key[0] == '$')
		json_array_append_new(found, json_string(key));
	return MHD_YES;
}

/*
 * The body of the 501 for the $-parameters @found, which must hold all @n
 * of them (a string each): NULL if it does not (one could not be
 * collected), or if any of the body could not be made. Never a body with
 * a message missing.
 */
json_t *fmd_redfish_unsupported_query_body(json_t *found, size_t n)
{
	json_t *info, *body, *v;
	char code[64];
	size_t i;

	if (!found || !n || json_array_size(found) != n)
		return NULL;
	info = json_array();
	if (!info)
		return NULL;
	json_array_foreach(found, i, v) {
		json_t *m;

		if (!json_is_string(v))
			goto fail;
		m = fmd_redfish_message(FMD_RF_QUERY_PARAMETER_UNSUPPORTED, NULL,
					NULL, 1, json_string_value(v));
		/* json_array_append_new() releases @m when it fails */
		if (!m || json_array_append_new(info, m))
			goto fail;
	}
	/* more than one message may be given: the code is GeneralError */
	fmd_redfish_message_id(FMD_RF_GENERAL_ERROR, code, sizeof(code));
	body = json_pack("{s:{s:s, s:s, s:O}}", "error",
			 "code", code,
			 "message", "Query parameters that start with $ are not supported",
			 "@Message.ExtendedInfo", info);
	json_decref(info);
	return body;
fail:
	json_decref(info);
	return NULL;
}

/*
 * cxl-fmd supports no query parameter, and its service root has no
 * ProtocolFeaturesSupported ("Shall include the ProtocolFeaturesSupported
 * object in the service root, if the service supports query parameters",
 * DSP0266 1.25.0 Section 7.3.1). That clause has services return "The HTTP
 * 501 Not Implemented status code for any unsupported query parameters
 * that start with $" and "An extended error that indicates the
 * unsupported query parameters for this resource"; the others are
 * ignored ("Shall ignore unknown or unsupported query parameters that do
 * not begin with $"). The extended error has one Base
 * QueryParameterUnsupported message for each (src/redfish/messages.c). A
 * request of any method is answered so: cxl-fmd's choice, as the clause
 * has query parameters only on GET. Returns false if there is none, and the request is handled as
 * usual; else true, the answer sent, and *@result what sending it gave.
 * Whether there is one is found with nothing allocated, so that running
 * out of memory never lets such a request through; a body that cannot be
 * made in full is replaced by a GeneralError one, still with 501
 * (cxl-fmd's choice).
 */
static bool send_unsupported_query(struct MHD_Connection *conn,
				   enum MHD_Result *result)
{
	json_t *found, *body = NULL;
	size_t n = 0;

	MHD_get_connection_values(conn, MHD_GET_ARGUMENT_KIND,
				  count_dollar_param, &n);
	if (!n)
		return false;
	found = json_array();
	if (found) {
		MHD_get_connection_values(conn, MHD_GET_ARGUMENT_KIND,
					  collect_dollar_param, found);
		body = fmd_redfish_unsupported_query_body(found, n);
		json_decref(found);
	}
	if (body)
		*result = send_json_response(conn, MHD_HTTP_NOT_IMPLEMENTED, body);
	else
		*result = send_error(conn, MHD_HTTP_NOT_IMPLEMENTED,
				     "Query parameters that start with $ are not supported",
				     RF_GENERAL("Remove the query parameters that start "
						"with $, and resubmit the request."));
	return true;
}

/*
 * The collection a POST to @url creates in, if @url is the Members of one
 * that takes a POST: "Submitting a POST request to a resource collection
 * is equivalent to submitting the same request to the Members property of
 * that resource collection. Services that support the addition of Members
 * to a resource collection shall support both forms." (DSP0266 1.25.0
 * Section 7.9). Allocated; NULL if @url is not such a Members.
 */
static char *members_collection(const char *url)
{
	char *norm_url = normalize_url(url);
	size_t len = norm_url ? strlen(norm_url) : 0;
	const size_t suffix = strlen("/Members");

	if (len > suffix && !strcmp(norm_url + len - suffix, "/Members")) {
		norm_url[len - suffix] = '\0';
		if (matches_any(post_routes, ARRAY_SIZE(post_routes), norm_url))
			return norm_url;
	}
	free(norm_url);
	return NULL;
}

/*
 * A request whose OData-Version is not 4.0: "Services shall reject
 * requests that specify an unsupported OData version. If a service
 * encounters an unsupported OData version, it should reject the request
 * with the HTTP 412 Precondition Failed status code." (DSP0266 1.25.0
 * Table 12). cxl-fmd supports 4.0 only, the version it answers with. A
 * request with none is taken as one of 4.0 ("Removed requirement for
 * clients to include the OData-Version HTTP header in all requests",
 * DSP0266's change log). Any method and any URI, before anything else is
 * looked at, so nothing is done. Base HeaderInvalid, whose argument
 * "shall contain the full request header, including the field name and
 * field value" (Base.1.24.0.json). Returns true, the answer sent and
 * *@result what sending it gave, if the request is answered so.
 */
static bool send_unsupported_odata_version(struct MHD_Connection *conn,
					   enum MHD_Result *result)
{
	const char *v = MHD_lookup_connection_value(conn, MHD_HEADER_KIND,
						    "OData-Version");
	char header[128];

	if (!v || !strcmp(v, "4.0"))
		return false;
	snprintf(header, sizeof(header), "OData-Version: %.100s", v);
	*result = send_error(conn, MHD_HTTP_PRECONDITION_FAILED,
			     "OData-Version is not supported: cxl-fmd supports 4.0 only. "
			     "Nothing was done",
			     fmd_redfish_message(FMD_RF_HEADER_INVALID,
				"Resubmit the request with OData-Version 4.0, or without "
				"the header.", NULL, 1, header));
	return true;
}

/*
 * Main request handler - dispatches to method-specific handlers
 */
static enum MHD_Result handle_request(void *cls,
				      struct MHD_Connection *conn,
				      const char *url,
				      const char *method,
				      const char *version,
				      const char *upload_data,
				      size_t *upload_data_size,
				      void **con_cls)
{
	struct fmd_ctx *ctx = cls;
	struct request_context *rctx = *con_cls;
	bool has_body;

	/* Require HTTP/1.x */
	if (strncmp(version, "HTTP/1.", 7) != 0) {
		return send_error(conn, MHD_HTTP_HTTP_VERSION_NOT_SUPPORTED,
				  "HTTP version not supported",
				  RF_GENERAL("Resubmit the request with HTTP/1.1."));
	}

	/* Check if this is a method that may have a request body */
	has_body = (strcmp(method, "POST") == 0 ||
		    strcmp(method, "PUT") == 0 ||
		    strcmp(method, "PATCH") == 0);

	/*
	 * MHD callback pattern:
	 * - GET/DELETE: Handle immediately (no body expected)
	 * - POST/PUT/PATCH: Wait for body data across multiple calls
	 */
	if (has_body) {
		if (!rctx) {
			rctx = request_context_new();
			if (!rctx)
				return MHD_NO;
			*con_cls = rctx;
			return MHD_YES;
		}

		if (*upload_data_size > 0) {
			/*
			 * Only append if we haven't already hit an error.
			 * If error is set, just drain the remaining data.
			 */
			if (rctx->error == 0) {
				int rc = request_context_append(rctx, upload_data,
								*upload_data_size);
				if (rc == -1) {
					rctx->error = MHD_HTTP_CONTENT_TOO_LARGE;
				} else if (rc == -2) {
					rctx->error = MHD_HTTP_INTERNAL_SERVER_ERROR;
				} else {
					fmd_dbg(ctx, "%s %s: buffered %zu bytes (total: %zu)",
						method, url, *upload_data_size, rctx->body_size);
				}
			}
			*upload_data_size = 0;
			return MHD_YES;
		}

		/* Body complete - check for errors before dispatching */
		if (rctx->error == MHD_HTTP_CONTENT_TOO_LARGE) {
			return send_error(conn, MHD_HTTP_CONTENT_TOO_LARGE,
					  "Request body too large (max 64KB)",
					  RF_MSG(FMD_RF_PAYLOAD_TOO_LARGE));
		} else if (rctx->error == MHD_HTTP_INTERNAL_SERVER_ERROR) {
			return send_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
					  "Failed to buffer request body",
					  RF_MSG(FMD_RF_INTERNAL_ERROR));
		}
	}

	/*
	 * Dispatch to method-specific handler under fabric_lock: shared for
	 * a GET, which only reads, and exclusive for anything else. The body
	 * of a request has arrived by now, so the lock is not held while a
	 * client is slow to send one.
	 */
	enum MHD_Result result;

	if (send_unsupported_odata_version(conn, &result))
		return result;
	if (send_unsupported_query(conn, &result))
		return result;

	if (strcmp(method, "GET") == 0) {
		pthread_rwlock_rdlock(&ctx->fabric_lock);
		result = handle_request_get(ctx, conn, url);
		pthread_rwlock_unlock(&ctx->fabric_lock);
		return result;
	}

	/* a POST to the Members of a collection is one to the collection */
	char *collection = strcmp(method, "POST") ? NULL : members_collection(url);

	if (collection)
		url = collection;

	pthread_rwlock_wrlock(&ctx->fabric_lock);
	if (send_precondition_failed(ctx, conn, method, url, &result))
		;
	else if (strcmp(method, "POST") == 0)
		result = handle_request_post(ctx, conn, url,
					     rctx->body, rctx->body_size);
	else if (strcmp(method, "PUT") == 0)
		result = handle_request_put(ctx, conn, url, rctx->body_size);
	else if (strcmp(method, "PATCH") == 0)
		result = handle_request_patch(ctx, conn, url,
					      rctx->body, rctx->body_size);
	else if (strcmp(method, "DELETE") == 0)
		result = handle_request_delete(ctx, conn, url);
	else
		result = send_method_not_allowed(ctx, conn, method, url);
	/* the read made for a condition is this request's alone */
	ctx->unbind_read[0] = '\0';
	pthread_rwlock_unlock(&ctx->fabric_lock);
	free(collection);

	/* carried out, or refused: the client has no answer to it yet */
	FMD_KILL_POINT_HANDLED("request:handled-before-response");
	return result;
}

static void request_completed(void *cls,
			      struct MHD_Connection *conn,
			      void **con_cls,
			      enum MHD_RequestTerminationCode toe)
{
	struct request_context *rctx = *con_cls;

	(void)cls;
	(void)conn;
	(void)toe;

	request_context_free(rctx);
	*con_cls = NULL;
	/* libmicrohttpd has given the whole response to the socket */
	FMD_KILL_POINT_ANSWERED("request:answered");
}

int fmd_redfish_start(struct fmd_ctx *ctx)
{
	unsigned int threads;

	if (!ctx)
		return -1;

	/*
	 * A pool of threads, each serving connections of its own. What may
	 * run at once is decided by fabric_lock, not here. libmicrohttpd
	 * makes a pool only of two threads or more: one is the single
	 * internal thread it has without the option.
	 */
	threads = ctx->config.http_threads ? ctx->config.http_threads :
					     FMD_DEFAULT_HTTP_THREADS;
	if (threads > 1)
		ctx->redfish.daemon = MHD_start_daemon(
			MHD_USE_INTERNAL_POLLING_THREAD | MHD_USE_ERROR_LOG,
			ctx->config.port,
			NULL, NULL,                    /* accept policy */
			handle_request, ctx,           /* request handler */
			MHD_OPTION_NOTIFY_COMPLETED, request_completed, NULL,
			MHD_OPTION_THREAD_POOL_SIZE, threads,
			MHD_OPTION_END);
	else
		ctx->redfish.daemon = MHD_start_daemon(
			MHD_USE_INTERNAL_POLLING_THREAD | MHD_USE_ERROR_LOG,
			ctx->config.port,
			NULL, NULL,                    /* accept policy */
			handle_request, ctx,           /* request handler */
			MHD_OPTION_NOTIFY_COMPLETED, request_completed, NULL,
			MHD_OPTION_END);

	if (!ctx->redfish.daemon) {
		fmd_err(ctx, "Failed to start HTTP daemon on port %d",
			ctx->config.port);
		return -1;
	}

	fmd_info(ctx, "Serving requests on %u thread%s", threads,
		 threads == 1 ? "" : "s");

	return 0;
}

void fmd_redfish_stop(struct fmd_ctx *ctx)
{
	if (!ctx || !ctx->redfish.daemon)
		return;

	MHD_stop_daemon(ctx->redfish.daemon);
	ctx->redfish.daemon = NULL;
}
