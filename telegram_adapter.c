#include "common.h"
#include "telegram_adapter.h"
#include "belya_channel.h"
#include "health_watcher.h"
#include "timeline_anomaly.h"
#include <curl/curl.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

static volatile bool g_telegram_interrupted = false;

static void telegram_sig_handler(int sig) {
    (void)sig;
    g_telegram_interrupted = true;
}

static size_t tg_curl_sink_cb(void *ptr, size_t size, size_t nmemb, void *userdata) {
    size_t total = size * nmemb;
    DynString *ds = (DynString *)userdata;
    dyn_str_append_len(ds, (const char *)ptr, total);
    return total;
}

static JsonValue *telegram_http_post(TelegramBot *bot, const char *method, const JsonValue *payload) {
    if (!bot || !bot->bot_token || !method) return NULL;

    CURL *curl = curl_easy_init();
    if (!curl) return NULL;

    char url[512];
    snprintf(url, sizeof(url), "https://api.telegram.org/bot%s/%s", bot->bot_token, method);

    char *json_body = payload ? json_serialize(payload) : xstrdup("{}");

    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Content-Type: application/json; charset=utf-8");

    DynString response_body = dyn_str_new();

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, json_body);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, tg_curl_sink_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response_body);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 8L);

    CURLcode code = curl_easy_perform(curl);

    free(json_body);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    if (code != CURLE_OK) {
        dyn_str_free(&response_body);
        return NULL;
    }

    JsonValue *root = json_parse(response_body.data);
    dyn_str_free(&response_body);
    return root;
}

static bool telegram_is_authorized(TelegramBot *bot, const char *chat_id) {
    if (!bot->allowed_chat_id || strlen(bot->allowed_chat_id) == 0) {
        // Zero-trust: Refuse all if allowed_chat_id is not explicitly configured
        return false;
    }
    if (!chat_id) return false;

    // Check exact match or comma-separated list
    char *list_copy = xstrdup(bot->allowed_chat_id);
    if (!list_copy) return false;
    char *token = strtok(list_copy, ", ");
    bool authorized = false;

    while (token) {
        if (strcmp(token, chat_id) == 0) {
            authorized = true;
            break;
        }
        token = strtok(NULL, ", ");
    }
    free(list_copy);
    return authorized;
}

TelegramBot *telegram_bot_init(const char *bot_token, const char *allowed_chat_id) {
    if (!bot_token || strlen(bot_token) == 0) return NULL;

    TelegramBot *bot = calloc(1, sizeof(TelegramBot));
    if (!bot) return NULL;
    bot->bot_token = xstrdup(bot_token);
    bot->allowed_chat_id = xstrdup(allowed_chat_id ? allowed_chat_id : "");
    if (!bot->bot_token || !bot->allowed_chat_id) {
        if (bot->bot_token) free(bot->bot_token);
        if (bot->allowed_chat_id) free(bot->allowed_chat_id);
        free(bot);
        return NULL;
    }
    bot->last_update_id = 0;
    bot->running = false;
    bot->last_activity_time = time(NULL);
    bot->autonomic_cycles_today = 0;
    bot->last_autonomic_time = 0;
    bot->last_autonomic_day = -1;
    bot->consecutive_poll_failures = 0;
    return bot;
}

bool telegram_bot_send_message(TelegramBot *bot, const char *chat_id, const char *text) {
    if (!bot || !chat_id || !text || strlen(text) == 0) return false;

    JsonValue *payload = json_create_object();
    json_obj_add(payload, "chat_id", json_create_string(chat_id));
    json_obj_add(payload, "text", json_create_string(text));

    JsonValue *resp = telegram_http_post(bot, "sendMessage", payload);
    json_free(payload);

    if (!resp) return false;
    bool ok = json_obj_get_bool(resp, "ok", false);
    json_free(resp);
    return ok;
}

double telegram_bot_send_status_message(TelegramBot *bot, const char *chat_id, const char *text) {
    if (!bot || !chat_id || !text || strlen(text) == 0) return 0;

    JsonValue *payload = json_create_object();
    json_obj_add(payload, "chat_id", json_create_string(chat_id));
    json_obj_add(payload, "text", json_create_string(text));

    JsonValue *resp = telegram_http_post(bot, "sendMessage", payload);
    json_free(payload);

    if (!resp) return 0;
    double msg_id = 0;
    JsonValue *res_obj = json_obj_get(resp, "result");
    if (res_obj) {
        msg_id = json_obj_get_num(res_obj, "message_id", 0);
    }
    json_free(resp);
    return msg_id;
}

bool telegram_bot_edit_message(TelegramBot *bot, const char *chat_id, double message_id, const char *text) {
    if (!bot || !chat_id || message_id <= 0 || !text || strlen(text) == 0) return false;

    JsonValue *payload = json_create_object();
    json_obj_add(payload, "chat_id", json_create_string(chat_id));
    json_obj_add(payload, "message_id", json_create_number(message_id));
    json_obj_add(payload, "text", json_create_string(text));

    JsonValue *resp = telegram_http_post(bot, "editMessageText", payload);
    json_free(payload);

    if (!resp) return false;
    bool ok = json_obj_get_bool(resp, "ok", false);
    json_free(resp);
    return ok;
}

bool telegram_bot_delete_message(TelegramBot *bot, const char *chat_id, double message_id) {
    if (!bot || !chat_id || message_id <= 0) return false;

    JsonValue *payload = json_create_object();
    json_obj_add(payload, "chat_id", json_create_string(chat_id));
    json_obj_add(payload, "message_id", json_create_number(message_id));

    JsonValue *resp = telegram_http_post(bot, "deleteMessage", payload);
    json_free(payload);

    if (!resp) return false;
    bool ok = json_obj_get_bool(resp, "ok", false);
    json_free(resp);
    return ok;
}

bool telegram_bot_send_chat_action(TelegramBot *bot, const char *chat_id, const char *action) {
    if (!bot || !chat_id || !action) return false;
    JsonValue *payload = json_create_object();
    json_obj_add(payload, "chat_id", json_create_string(chat_id));
    json_obj_add(payload, "action", json_create_string(action));
    JsonValue *resp = telegram_http_post(bot, "sendChatAction", payload);
    json_free(payload);
    if (!resp) return false;
    bool ok = json_obj_get_bool(resp, "ok", false);
    json_free(resp);
    return ok;
}

bool telegram_bot_send_chunks(TelegramBot *bot, const char *chat_id, const char *text) {
    if (!bot || !chat_id || !text) return false;

    size_t len = strlen(text);
    const size_t CHUNK_SIZE = 3800; // Telegram limit is 4096, stay safely below

    if (len <= CHUNK_SIZE) {
        return telegram_bot_send_message(bot, chat_id, text);
    }

    size_t offset = 0;
    while (offset < len) {
        size_t take = (len - offset > CHUNK_SIZE) ? CHUNK_SIZE : (len - offset);

        // M3: never split a UTF-8 sequence mid-codepoint.
        // If the byte right at the cut is a continuation byte (0b10xxxxxx),
        // back off until we land on a boundary (lead byte or ASCII).
        while (take > 0) {
            unsigned char b = (unsigned char)text[offset + take];
            if ((b & 0xC0) != 0x80) break; // not a continuation byte: safe boundary
            take--;
        }
        // If the whole chunk is one giant multibyte run (unlikely), fall back to min 1 byte
        if (take == 0) take = 1;

        // Prefer splitting on a newline if one exists reasonably close to the boundary
        // (keeps code blocks / lists intact and avoids Telegram "message is too long"
        // on markdown from a truncated fence). Search backwards within a bounded window.
        if (take < len - offset) {
            size_t win = take > 400 ? 400 : take;
            size_t nl = take;
            while (nl > 0 && (take - nl) < win && text[offset + nl - 1] != '\n') nl--;
            if (nl > 0 && text[offset + nl - 1] == '\n') take = nl;
        }

        char *chunk = malloc(take + 1);
        if (!chunk) break;
        memcpy(chunk, text + offset, take);
        chunk[take] = '\0';

        telegram_bot_send_message(bot, chat_id, chunk);
        free(chunk);

        offset += take;
        struct timespec ts = {0, 50000000L};
        nanosleep(&ts, NULL); // 50ms delay between consecutive Telegram messages
    }
    return true;
}

typedef struct {
    TelegramBot *bot;
    char current_chat_id[64];
} TelegramPromptContext;

static void telegram_html_escape(const char *in, char *out, size_t out_sz) {
    if (!in) { if (out_sz > 0) out[0] = '\0'; return; }
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && o + 8 < out_sz; p++) {
        switch (*p) {
            case '&': memcpy(out + o, "&amp;", 5); o += 5; break;
            case '<': memcpy(out + o, "&lt;", 4); o += 4; break;
            case '>': memcpy(out + o, "&gt;", 4); o += 4; break;
            case '"': memcpy(out + o, "&quot;", 6); o += 6; break;
            case '\'': memcpy(out + o, "&#39;", 5); o += 5; break;
            default: out[o++] = (char)*p; break;
        }
    }
    out[o] = '\0';
}

static bool telegram_permission_prompt_callback(BelyaHarness *h, const char *name, const char *args, void *userdata) {
    (void)h;
    TelegramPromptContext *ctx = (TelegramPromptContext *)userdata;
    if (!ctx || !ctx->bot || strlen(ctx->current_chat_id) == 0) return false;

    char prompt_text[4096];
    char esc_args[1024];
    telegram_html_escape(args ? args : "{}", esc_args, sizeof(esc_args));
    char esc_name[128];
    telegram_html_escape(name ? name : "unknown", esc_name, sizeof(esc_name));
    snprintf(prompt_text, sizeof(prompt_text),
        "🛡️ <b>Security Gate: Authorization Required</b>\n\n"
        "<b>Tool:</b> <code>%s</code>\n"
        "<b>Arguments:</b>\n<code>%s</code>",
        esc_name, esc_args);

    // Build Inline Keyboard
    JsonValue *payload = json_create_object();
    json_obj_add(payload, "chat_id", json_create_string(ctx->current_chat_id));
    json_obj_add(payload, "text", json_create_string(prompt_text));
    json_obj_add(payload, "parse_mode", json_create_string("HTML"));

    JsonValue *markup = json_create_object();
    JsonValue *keyboard = json_create_array();
    JsonValue *row = json_create_array();

    JsonValue *btn_app = json_create_object();
    json_obj_add(btn_app, "text", json_create_string("✅ Approve"));
    json_obj_add(btn_app, "callback_data", json_create_string("approve"));
    json_arr_add(row, btn_app);

    JsonValue *btn_deny = json_create_object();
    json_obj_add(btn_deny, "text", json_create_string("❌ Deny"));
    json_obj_add(btn_deny, "callback_data", json_create_string("deny"));
    json_arr_add(row, btn_deny);

    json_arr_add(keyboard, row);
    json_obj_add(markup, "inline_keyboard", keyboard);
    json_obj_add(payload, "reply_markup", markup);

    JsonValue *send_resp = telegram_http_post(ctx->bot, "sendMessage", payload);
    json_free(payload);

    if (!send_resp) return false;

    // Extract message_id to edit later
    JsonValue *res_obj = json_obj_get(send_resp, "result");
    double msg_id = res_obj ? json_obj_get_num(res_obj, "message_id", 0) : 0;
    json_free(send_resp);

    // Poll for callback_query response (up to 60 seconds timeout)
    int poll_attempts = 30; // 30 * 2s = 60s
    bool decision = false;
    bool answered = false;

    while (!answered && poll_attempts-- > 0 && !g_telegram_interrupted) {
        JsonValue *up_payload = json_create_object();
        json_obj_add(up_payload, "offset", json_create_number(ctx->bot->last_update_id + 1));
        json_obj_add(up_payload, "timeout", json_create_number(2));

        JsonValue *up_resp = telegram_http_post(ctx->bot, "getUpdates", up_payload);
        json_free(up_payload);

        if (up_resp) {
            JsonValue *updates = json_obj_get(up_resp, "result");
            if (updates && updates->type == JSON_ARRAY) {
                for (size_t i = 0; i < updates->u.array.count; i++) {
                    JsonValue *up = updates->u.array.items[i];
                    long u_id = (long)json_obj_get_num(up, "update_id", 0);
                    if (u_id > ctx->bot->last_update_id) {
                        ctx->bot->last_update_id = u_id;
                    }

                    JsonValue *cb = json_obj_get(up, "callback_query");
                    if (cb) {
                        const char *cb_id = json_obj_get_str(cb, "id");
                        const char *data = json_obj_get_str(cb, "data");
                        JsonValue *cb_msg = json_obj_get(cb, "message");
                        double cb_msg_id = cb_msg ? json_obj_get_num(cb_msg, "message_id", 0) : 0;

                        // M1: verify the callback sender before honoring an authorization decision.
                        // Only the bot's configured owner (allowed_chat_id) may approve/deny —
                        // in a group chat an arbitrary member must NOT be able to approve.
                        bool sender_ok = false;
                        JsonValue *cb_from = json_obj_get(cb, "from");
                        double from_id = cb_from ? json_obj_get_num(cb_from, "id", 0) : 0;
                        if (from_id > 0 && ctx->bot->allowed_chat_id && strlen(ctx->bot->allowed_chat_id) > 0) {
                            char from_str[32];
                            snprintf(from_str, sizeof(from_str), "%.0f", from_id);
                            /* allowed_chat_id may be a comma-separated list; accept any entry */
                            char *list_copy = xstrdup(ctx->bot->allowed_chat_id);
                            if (list_copy) {
                                char *saveptr = NULL;
                                for (char *tok = strtok_r(list_copy, ",", &saveptr); tok; tok = strtok_r(NULL, ",", &saveptr)) {
                                    while (*tok == ' ') tok++;
                                    char *end = tok + strlen(tok);
                                    while (end > tok && (end[-1] == ' ' || end[-1] == '\r' || end[-1] == '\n')) *--end = '\0';
                                    if (strcmp(tok, from_str) == 0) { sender_ok = true; break; }
                                }
                                free(list_copy);
                            }
                        }
                        if (!sender_ok) {
                            if (cb_id) {
                                JsonValue *ans_p = json_create_object();
                                json_obj_add(ans_p, "callback_query_id", json_create_string(cb_id));
                                json_obj_add(ans_p, "text", json_create_string("⛔ Unauthorized"));
                                JsonValue *ans_r = telegram_http_post(ctx->bot, "answerCallbackQuery", ans_p);
                                json_free(ans_p);
                                if (ans_r) json_free(ans_r);
                            }
                            continue;
                        }

                        // Only accept authorization decision if callback matches the message we just prompted
                        if (msg_id > 0 && cb_msg_id > 0 && (long)cb_msg_id != (long)msg_id) {
                            continue;
                        }

                        if (data) {
                            if (strcmp(data, "approve") == 0) {
                                decision = true;
                                answered = true;
                            } else if (strcmp(data, "deny") == 0) {
                                decision = false;
                                answered = true;
                            }

                            // Answer callback query
                            if (cb_id) {
                                JsonValue *ans_p = json_create_object();
                                json_obj_add(ans_p, "callback_query_id", json_create_string(cb_id));
                                json_obj_add(ans_p, "text", json_create_string(decision ? "Approved" : "Denied"));
                                JsonValue *ans_r = telegram_http_post(ctx->bot, "answerCallbackQuery", ans_p);
                                json_free(ans_p);
                                if (ans_r) json_free(ans_r);
                            }
                            break;
                        }
                    }
                }
            }
            json_free(up_resp);
        }
    }

    // Edit message with decision result
    if (msg_id > 0) {
        char edit_text[4096];
        char esc_args2[1024];
        telegram_html_escape(args ? args : "{}", esc_args2, sizeof(esc_args2));
        char esc_name2[128];
        telegram_html_escape(name ? name : "unknown", esc_name2, sizeof(esc_name2));
        snprintf(edit_text, sizeof(edit_text),
            "🛡️ <b>Security Gate:</b> %s\n"
            "<b>Tool:</b> <code>%s</code>\n"
            "<b>Decision:</b> %s",
            esc_name2, esc_args2, decision ? "✅ <b>APPROVED</b>" : "❌ <b>DENIED</b>");

        JsonValue *edit_p = json_create_object();
        json_obj_add(edit_p, "chat_id", json_create_string(ctx->current_chat_id));
        json_obj_add(edit_p, "message_id", json_create_number(msg_id));
        json_obj_add(edit_p, "text", json_create_string(edit_text));
        json_obj_add(edit_p, "parse_mode", json_create_string("HTML"));

        JsonValue *edit_r = telegram_http_post(ctx->bot, "editMessageText", edit_p);
        json_free(edit_p);
        if (edit_r) json_free(edit_r);
    }

    return decision;
}

/* H9: the documented "idle >= 30m, max 3 cycles/day, >= 2h apart" gate lived only in
   memory, so every daemon restart handed the loop a fresh allowance - 11 cycles were
   measured in a 24h window against a 3/day limit. Derive the counters from agent_timeline
   (which the cycle already writes to) once per process, so the cap survives restarts. */
static void autonomic_state_load_from_timeline(TelegramBot *bot, BelyaHarness *harness) {
    if (!bot || !harness || !harness->agent || !harness->agent->db) return;
    sqlite3_stmt *st = NULL;
    const char *q =
        "SELECT (SELECT COUNT(*) FROM agent_timeline "
        "        WHERE event_type='autonomic_cycle' AND created_at >= date('now')), "
        "       COALESCE((SELECT strftime('%s', MAX(created_at)) FROM agent_timeline "
        "        WHERE event_type='autonomic_cycle'), 0);";
    if (sqlite3_prepare_v2(harness->agent->db, q, -1, &st, NULL) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW) {
            bot->autonomic_cycles_today = sqlite3_column_int(st, 0);
            long long last = sqlite3_column_int64(st, 1);
            if (last > 0) bot->last_autonomic_time = (time_t)last;
        }
    }
    sqlite3_finalize(st);
}

void telegram_bot_run(TelegramBot *bot, BelyaHarness *harness) {
    if (!bot || !harness) return;

    bot->running = true;
    g_telegram_interrupted = false;
    signal(SIGINT, telegram_sig_handler);
    signal(SIGTERM, telegram_sig_handler);

    TelegramPromptContext prompt_ctx;
    prompt_ctx.bot = bot;
    memset(prompt_ctx.current_chat_id, 0, sizeof(prompt_ctx.current_chat_id));

    harness->permission_prompt_fn = telegram_permission_prompt_callback;
    harness->permission_userdata = &prompt_ctx;

    printf("\033[1;32m=== Almaz Sovereign Telegram Bot Daemon Online (Evolution 4.0) ===\033[0m\n");
    printf("Allowed Chat ID: \033[1;36m%s\033[0m\n", strlen(bot->allowed_chat_id) > 0 ? bot->allowed_chat_id : "[None - Zero Trust Mode]");
    printf("Model:           \033[1;33m%s\033[0m\n", harness->agent->gateway->model);
    printf("Listening for Telegram updates via long polling...\n\n");

    while (bot->running && !g_telegram_interrupted) {
        belya_omnichannel_poll_env(harness);
        JsonValue *poll_p = json_create_object();
        json_obj_add(poll_p, "offset", json_create_number(bot->last_update_id + 1));
        json_obj_add(poll_p, "timeout", json_create_number(5));

        JsonValue *poll_resp = telegram_http_post(bot, "getUpdates", poll_p);
        json_free(poll_p);

        /* H4: run the health watcher BEFORE the poll-failure branch so it
           also runs while the network is down (Telegram outage = the exact
           scenario monitoring exists for). */
        static HealthWatcher s_health_watcher = {0};
        time_t hw_now = time(NULL);
        if (hw_now - s_health_watcher.last_check_time >= 60) {
            health_watcher_run(&s_health_watcher, harness->agent,
                               harness->agent ? harness->agent->gateway : NULL, bot);
        }

        if (!poll_resp) {
            bot->consecutive_poll_failures++;
            sleep(2); // Network sleep
            continue;
        }
        bot->consecutive_poll_failures = 0;

        JsonValue *updates = json_obj_get(poll_resp, "result");
        if (updates && updates->type == JSON_ARRAY) {
            if (updates->u.array.count == 0) {
                // Autonomic Subconscious Idle Loop
                time_t now = time(NULL);
                struct tm tm_now;
                localtime_r(&now, &tm_now);
                if (bot->last_autonomic_day != tm_now.tm_yday) {
                    bot->autonomic_cycles_today = 0;
                    bot->last_autonomic_day = tm_now.tm_yday;
                }

                if (!bot->autonomic_state_loaded) {   /* H9: survive restarts */
                    autonomic_state_load_from_timeline(bot, harness);
                    bot->autonomic_state_loaded = 1;
                }

                double idle_sec = difftime(now, bot->last_activity_time);
                double since_last_cycle = difftime(now, bot->last_autonomic_time);

                // Idle >= 30m (1800s), max 3 cycles/day, >= 2h (7200s) spacing
                if (idle_sec >= 1800.0 && bot->autonomic_cycles_today < 3 && since_last_cycle >= 7200.0) {
                    bot->last_autonomic_time = now;
                    bot->autonomic_cycles_today++;
                    printf("\n\033[1;35m[Almaz Autonomic Subconscious]\033[0m Triggering idle cycle (%d/3 today, idle %.0fs)...\n",
                           bot->autonomic_cycles_today, idle_sec);
                    char *alert = NULL;
                    almaz_autonomic_cognition_cycle(harness, &alert);
                    int anomalies = timeline_anomaly_scan(harness->agent);
                    if (anomalies > 0) {
                        printf("[Almaz Autonomic Subconscious] %d timeline anomaly(ies) detected; goals enqueued.\n", anomalies);
                    }
                    if (alert) {
                        if (bot->allowed_chat_id && strlen(bot->allowed_chat_id) > 0) {
                            telegram_bot_send_message(bot, bot->allowed_chat_id, alert);
                        }
                        free(alert);
                    }
                }
            } else {
                for (size_t i = 0; i < updates->u.array.count; i++) {
                    JsonValue *up = updates->u.array.items[i];
                    long u_id = (long)json_obj_get_num(up, "update_id", 0);
                    if (u_id > bot->last_update_id) {
                        bot->last_update_id = u_id;
                    }

                    JsonValue *msg = json_obj_get(up, "message");
                    if (!msg) continue;

                    JsonValue *chat = json_obj_get(msg, "chat");
                    if (!chat) continue;

                    double cid_num = json_obj_get_num(chat, "id", 0);
                    char chat_id_str[64];
                    snprintf(chat_id_str, sizeof(chat_id_str), "%.0f", cid_num);

                    const char *text = json_obj_get_str(msg, "text");
                    if (!text || strlen(text) == 0) continue;

                    // Security Authorization Check
                    if (!telegram_is_authorized(bot, chat_id_str)) {
                        printf("\033[1;31m[Security Alert] Blocked unauthorized message from Chat ID: %s\033[0m\n", chat_id_str);
                        char warn[256];
                        snprintf(warn, sizeof(warn), "⛔ <b>Access Denied:</b> Your Telegram Chat ID (<code>%s</code>) is not authorized on this VPS.", chat_id_str);
                        telegram_bot_send_message(bot, chat_id_str, warn);
                        continue;
                    }

                    bot->last_activity_time = time(NULL);

                snprintf(prompt_ctx.current_chat_id, sizeof(prompt_ctx.current_chat_id), "%s", chat_id_str);

                // Handle Telegram Commands
                if (strcmp(text, "/start") == 0 || strcmp(text, "/help") == 0) {
                    char welcome[8192];
                    snprintf(welcome, sizeof(welcome),
                        "💎 <b>Almaz Autonomous Software Organism Online (v0.2.0-organism)</b>\n\n"
                        "<b>Active Model:</b> <code>%s</code>\n"
                        "<b>CWD:</b> <code>%s</code>\n"
                        "<b>Context Messages:</b> <code>%zu (%zu estimated tokens)</code>\n"
                        "<b>Lifetime Turns:</b> <code>%zu</code> | <b>RSS:</b> <code>%.2f MB</code>\n\n"
                        "<b>Commands:</b>\n"
                        "/status - System status, affective state & lifetime telemetry\n"
                        "/goals - Intrinsic deterministic goal engine status\n"
                        "/cycle - Trigger manual autonomic subconscious cycle\n"
                        "/selfmodel - Introspect persistent SARSI self-model\n"
                        "/cache - Prompt cache economics & hit rates\n"
                        "/tools - List registered organism tools\n"
                        "/agency - Multi-agent orchestration pipeline\n"
                        "/skills - Search or inspect procedural skills\n"
                        "/checkpoint - Create Git & memory checkpoint\n"
                        "/rollback - Restore previous checkpoint\n"
                        "/timeline - Recent Gomaa timeline events\n"
                        "/sessions - Checkpointed sessions\n"
                        "/rules - Active repository rules\n"
                        "/clear - Clear conversation history\n"
                        "/compact - Compact older turns\n\n"
                        "Send any instructions directly to start autonomous execution!",
                        harness->agent->gateway->model, harness->cwd,
                        harness->agent->msg_count, belya_agent_total_tokens(harness->agent),
                        harness->agent->lifetime_turns, belya_get_current_rss_mb());
                    telegram_bot_send_message(bot, chat_id_str, welcome);
                    continue;
                }

                if (strcmp(text, "/status") == 0) {
                    size_t total_p = harness->agent->total_prompt_tokens;
                    size_t total_c = harness->agent->total_cached_tokens;
                    double hit_rate = (total_p > 0) ? ((double)total_c / (double)total_p * 100.0) : 0.0;
                    size_t total_t = harness->agent->lifetime_tool_calls;
                    double tool_sr = total_t > 0 ? ((double)harness->agent->lifetime_successes / (double)total_t * 100.0) : 100.0;
                    char status_msg[8192];
                    snprintf(status_msg, sizeof(status_msg),
                        "📊 <b>Almaz Organism Status (v0.2.0-organism)</b>\n"
                        "• Model: <code>%s</code>\n"
                        "• CWD: <code>%s</code>\n"
                        "• Memory Engine: <code>%s</code>\n"
                        "• Context: <code>%zu messages (%zu estimated tokens)</code>\n"
                        "• Active RSS: <code>%.2f MB</code>\n"
                        "• Lifetime Turns: <code>%zu</code>\n"
                        "• Lifetime Tool Calls: <code>%zu</code> (Success: <code>%.1f%% [%zu/%zu]</code>)\n"
                        "• Affective State: Confidence: <code>%.2f</code> | Frustration: <code>%.2f</code>\n"
                        "• Autonomic Cycles Today: <code>%d / 3</code>\n"
                        "• Prompt Caching: <code>%s</code>\n"
                        "• Cache Hit Rate: <code>%.2f%% (%zu / %zu tokens)</code>",
                        harness->agent->gateway->model, harness->cwd,
                        harness->agent->has_fts5 ? "SQLite FTS5 + Salience Ranking" : "Standard SQLite",
                        harness->agent->msg_count, belya_agent_total_tokens(harness->agent),
                        belya_get_current_rss_mb(),
                        harness->agent->lifetime_turns,
                        total_t, tool_sr, harness->agent->lifetime_successes, total_t,
                        (double)harness->agent->confidence, (double)harness->agent->frustration,
                        bot->autonomic_cycles_today,
                        harness->agent->gateway->prompt_caching ? "Enabled" : "Disabled",
                        hit_rate, total_c, total_p);
                    telegram_bot_send_message(bot, chat_id_str, status_msg);
                    continue;
                }

                if (strcmp(text, "/cache") == 0) {
                    size_t total_p = harness->agent->total_prompt_tokens;
                    size_t total_c = harness->agent->total_cached_tokens;
                    double hit_rate = (total_p > 0) ? ((double)total_c / (double)total_p * 100.0) : 0.0;
                    char cache_msg[512];
                    snprintf(cache_msg, sizeof(cache_msg),
                        "⚡ <b>Prompt Cache Economics</b>\n\n"
                        "• Prompt Tokens: <code>%zu</code>\n"
                        "• Completion Tokens: <code>%zu</code>\n"
                        "• Cached Tokens: <code>%zu</code>\n"
                        "• Cache Hit Rate: <b>%.2f%%</b>",
                        total_p, harness->agent->total_completion_tokens, total_c, hit_rate);
                    telegram_bot_send_message(bot, chat_id_str, cache_msg);
                    continue;
                }

                if (strncmp(text, "/skills", 7) == 0) {
                    const char *q = strlen(text) > 7 ? text + 7 : "";
                    while (*q == ' ') q++;
                    char *sk = belya_agent_search_skills(harness->agent, q);
                    telegram_bot_send_chunks(bot, chat_id_str, sk ? sk : "No skills found.");
                    if (sk) free(sk);
                    continue;
                }

                if (strncmp(text, "/checkpoint", 11) == 0) {
                    const char *lbl = strlen(text) > 11 ? text + 11 : "";
                    while (*lbl == ' ') lbl++;
                    if (belya_agent_create_checkpoint(harness->agent, strlen(lbl) > 0 ? lbl : "telegram_manual")) {
                        telegram_bot_send_message(bot, chat_id_str, "✅ Checkpoint created successfully.");
                    } else {
                        telegram_bot_send_message(bot, chat_id_str, "❌ Failed to create checkpoint.");
                    }
                    continue;
                }

                if (strncmp(text, "/rollback", 9) == 0) {
                    const char *cid = strlen(text) > 9 ? text + 9 : "";
                    while (*cid == ' ') cid++;
                    if (belya_agent_rollback_to_checkpoint(harness->agent, strlen(cid) > 0 ? cid : NULL)) {
                        char rmsg[128];
                        snprintf(rmsg, sizeof(rmsg), "⏪ Rollback completed. %zu messages active.", harness->agent->msg_count);
                        telegram_bot_send_message(bot, chat_id_str, rmsg);
                    } else {
                        telegram_bot_send_message(bot, chat_id_str, "❌ Rollback failed (no checkpoint found).");
                    }
                    continue;
                }

                if (strcmp(text, "/timeline") == 0) {
                    char *tl = belya_agent_get_timeline(harness->agent, 10);
                    telegram_bot_send_chunks(bot, chat_id_str, tl);
                    free(tl);
                    continue;
                }

                if (strcmp(text, "/sessions") == 0) {
                    char *sess_list = belya_agent_list_sessions(harness->agent);
                    telegram_bot_send_chunks(bot, chat_id_str, sess_list);
                    free(sess_list);
                    continue;
                }

                if (strncmp(text, "/save", 5) == 0) {
                    const char *sid = strlen(text) > 5 ? text + 5 : "telegram_session";
                    while (*sid == ' ') sid++;
                    if (strlen(sid) == 0) sid = "telegram_session";
                    if (belya_agent_save_session(harness->agent, sid, sid)) {
                        char smsg[256];
                        snprintf(smsg, sizeof(smsg), "💾 Session <code>%.128s</code> saved to database.", sid);
                        telegram_bot_send_message(bot, chat_id_str, smsg);
                    } else {
                        telegram_bot_send_message(bot, chat_id_str, "❌ Failed to save session.");
                    }
                    continue;
                }

                if (strncmp(text, "/resume", 7) == 0) {
                    const char *sid = strlen(text) > 7 ? text + 7 : "";
                    while (*sid == ' ') sid++;
                    if (strlen(sid) > 0) {
                        if (belya_agent_load_session(harness->agent, sid)) {
                            char rmsg[256];
                            snprintf(rmsg, sizeof(rmsg), "📂 Session <code>%.128s</code> loaded (%zu messages restored).", sid, harness->agent->msg_count);
                            telegram_bot_send_message(bot, chat_id_str, rmsg);
                        } else {
                            telegram_bot_send_message(bot, chat_id_str, "❌ Session not found.");
                        }
                    } else {
                        telegram_bot_send_message(bot, chat_id_str, "Usage: /resume <session_id>");
                    }
                    continue;
                }

                if (strcmp(text, "/reflect") == 0) {
                    char *ref = belya_agent_reflect_and_distill(harness->agent);
                    telegram_bot_send_chunks(bot, chat_id_str, ref);
                    free(ref);
                    continue;
                }

                if (strcmp(text, "/goals") == 0) {
                    sqlite3_stmt *g_stmt = NULL;
                    const char *g_sql = "SELECT id, goal, category, priority, status, result_summary FROM agent_goals ORDER BY id DESC LIMIT 10;";
                    DynString g_ds = dyn_str_new();
                    dyn_str_append(&g_ds, "🎯 <b>Almaz Intrinsic Goals:</b>\n\n");
                    if (harness->agent->db && sqlite3_prepare_v2(harness->agent->db, g_sql, -1, &g_stmt, NULL) == SQLITE_OK) {
                        int g_cnt = 0;
                        while (sqlite3_step(g_stmt) == SQLITE_ROW) {
                            g_cnt++;
                            int gid = sqlite3_column_int(g_stmt, 0);
                            const char *gn = (const char *)sqlite3_column_text(g_stmt, 1);
                            const char *gc = (const char *)sqlite3_column_text(g_stmt, 2);
                            int gp = sqlite3_column_int(g_stmt, 3);
                            const char *gs = (const char *)sqlite3_column_text(g_stmt, 4);
                            const char *gr = (const char *)sqlite3_column_text(g_stmt, 5);
                            dyn_str_appendf(&g_ds, "%s <b>#%d [%s]</b>: <code>%s</code> (P:%d)\n",
                                (gs && strcmp(gs, "completed") == 0) ? "✅" : "⏳",
                                gid, gc ? gc : "GENERAL", gn ? gn : "", gp);
                            if (gr && strlen(gr) > 0) {
                                dyn_str_appendf(&g_ds, "   <i>Result: %.120s</i>\n", gr);
                            }
                        }
                        sqlite3_finalize(g_stmt);
                        if (g_cnt == 0) dyn_str_append(&g_ds, "No intrinsic goals recorded yet. Run /cycle to trigger autonomic maintenance.");
                    } else {
                        dyn_str_append(&g_ds, "Failed to query agent_goals table.");
                    }
                    telegram_bot_send_chunks(bot, chat_id_str, g_ds.data);
                    dyn_str_free(&g_ds);
                    continue;
                }

                if (strcmp(text, "/cycle") == 0) {
                    telegram_bot_send_message(bot, chat_id_str, "🌀 <i>Initiating manual autonomic subconscious cognition cycle...</i>");
                    char *alert = NULL;
                    almaz_autonomic_cognition_cycle(harness, &alert);
                    char cmsg[512];
                    snprintf(cmsg, sizeof(cmsg),
                        "✅ <b>Autonomic Subconscious Cycle Complete</b>\n"
                        "• Turns: <code>%zu</code> (Lifetime: <code>%zu</code>)\n"
                        "• Active RSS: <code>%.2f MB</code>\n"
                        "• Confidence: <code>%.2f</code> | Frustration: <code>%.2f</code>\n"
                        "• Goal processed: Check /goals",
                        harness->agent->turn_count, harness->agent->lifetime_turns,
                        belya_get_current_rss_mb(),
                        (double)harness->agent->confidence, (double)harness->agent->frustration);
                    telegram_bot_send_message(bot, chat_id_str, cmsg);
                    if (alert) {
                        telegram_bot_send_message(bot, chat_id_str, alert);
                        free(alert);
                    }
                    continue;
                }

                if (strcmp(text, "/selfmodel") == 0) {
                    char *sm = almaz_agent_get_self_model(harness->agent);
                    if (sm) {
                        telegram_bot_send_chunks(bot, chat_id_str, sm);
                        free(sm);
                    } else {
                        telegram_bot_send_message(bot, chat_id_str, "Self-model record unavailable.");
                    }
                    continue;
                }

                if (strcmp(text, "/tools") == 0) {
                    DynString td = dyn_str_new();
                    dyn_str_appendf(&td, "🛠️ <b>Registered Tools (%zu):</b>\n\n", harness->tool_count);
                    for (size_t t = 0; t < harness->tool_count; t++) {
                        const char *origin = harness->tools[t].mcp_client ? " [MCP]" : (harness->tools[t].custom_script_path ? " [Custom]" : "");
                        dyn_str_appendf(&td, "• <code>%s</code> [%s]%s: %s\n",
                            harness->tools[t].name,
                            harness->tools[t].security == PERM_ALLOW ? "ALLOW" : "ASK",
                            origin,
                            t < harness->agent->schema_count ? harness->agent->schemas[t].description : "");
                    }
                    telegram_bot_send_chunks(bot, chat_id_str, td.data);
                    dyn_str_free(&td);
                    continue;
                }

                if (strcmp(text, "/clear") == 0 || strcmp(text, "/reset") == 0 || strcmp(text, "/new") == 0) {
                    belya_agent_clear_history(harness->agent);
                    belya_agent_save_session(harness->agent, "telegram_active", "Active Telegram Session");
                    telegram_bot_send_message(bot, chat_id_str, "🧹 Session reset. Conversation history cleared (system prompt and persistent SQLite memory preserved).");
                    continue;
                }

                if (strcmp(text, "/compact") == 0) {
                    belya_agent_compact_history(harness->agent, 10);
                    char cmsg[128];
                    snprintf(cmsg, sizeof(cmsg), "📦 History compacted to %zu messages.", harness->agent->msg_count);
                    telegram_bot_send_message(bot, chat_id_str, cmsg);
                    continue;
                }

                if (strcmp(text, "/restart") == 0) {
                    telegram_bot_send_message(bot, chat_id_str, "🔄 Reloading Belya service via systemd (launching updated binary)...");
                    sleep(1);
                    exit(0); // Systemd Restart=always will relaunch immediately with freshly compiled binary
                }

                if (strncmp(text, "/agency", 7) == 0) {
                    const char *task = strlen(text) > 7 ? text + 7 : "";
                    while (*task == ' ') task++;
                    if (strlen(task) == 0) {
                        char *manifests = belya_agent_list_manifests(harness->agent);
                        DynString resp = dyn_str_new();
                        dyn_str_append(&resp, "🏛️ <b>Belya Agency Architecture:</b>\n\n");
                        dyn_str_append(&resp, manifests ? manifests : "No subagents registered.\n");
                        dyn_str_append(&resp, "\nUsage: <code>/agency &lt;task description&gt;</code>");
                        telegram_bot_send_chunks(bot, chat_id_str, resp.data);
                        dyn_str_free(&resp);
                        if (manifests) free(manifests);
                    } else {
                        telegram_bot_send_message(bot, chat_id_str, "🚀 Dispatching Belya Agency Chief-of-Staff triage and pipeline...");
                        char **pipeline = NULL;
                        size_t count = 0;
                        char *direct = NULL;
                        belya_agency_triage(harness, task, &pipeline, &count, &direct);
                        if (direct) {
                            telegram_bot_send_message(bot, chat_id_str, direct);
                            free(direct);
                        } else if (count > 0) {
                            char *report = belya_agency_execute_pipeline(harness, task, (const char **)pipeline, count);
                            if (report) {
                                telegram_bot_send_chunks(bot, chat_id_str, report);
                                free(report);
                            }
                        }
                        if (pipeline) {
                            for (size_t k = 0; k < count; k++) free(pipeline[k]);
                            free(pipeline);
                        }
                    }
                    continue;
                }

                // Process User Turn
                printf("\033[1;35m[Telegram Input from %s]:\033[0m %s\n", chat_id_str, text);
                belya_agent_add_message(harness->agent, "user", text);

                bool turn_running = true;
                int max_steps = 10; // Adaptive high-speed step budget
                double status_msg_id = 0;
                char last_status_text[256] = {0};
                char *final_response_text = NULL;
                DynString accum_content = dyn_str_new();

                belya_harness_reset_turn_state(harness);

                while (turn_running && max_steps-- > 0 && !g_telegram_interrupted) {
                    telegram_bot_send_chat_action(bot, chat_id_str, "typing");
                    ModelGatewayResponse resp = belya_agent_step(harness->agent);

                    if (resp.content && strlen(resp.content) > 0) {
                        if (!resp.has_tool_call) {
                            // Check verification guard before concluding
                            if (harness->files_modified_in_turn && !harness->verification_performed_in_turn && !harness->verification_guard_tripped && max_steps > 1) {
                                harness->verification_guard_tripped = true;
                                belya_agent_add_message(harness->agent, "user",
                                    "[HARNESS VERIFICATION GUARD]: Files were modified during this turn, but no test, build, or verification command has been executed. "
                                    "Run a verification step (e.g. compile, run tests, or inspect diff) to verify the changes before concluding.");
                                model_gateway_response_free(&resp);
                                continue;
                            }
                            // Pure conversational response - save as final
                            if (final_response_text) free(final_response_text);
                            final_response_text = xstrdup(resp.content);
                            turn_running = false;
                        } else {
                            // Accumulate reasoning and partial explanations alongside tool calls
                            if (accum_content.len > 0) dyn_str_append(&accum_content, "\n\n");
                            dyn_str_append(&accum_content, resp.content);
                        }
                    } else if (!resp.has_tool_call) {
                        if (harness->files_modified_in_turn && !harness->verification_performed_in_turn && !harness->verification_guard_tripped && max_steps > 1) {
                            harness->verification_guard_tripped = true;
                            belya_agent_add_message(harness->agent, "user",
                                "[HARNESS VERIFICATION GUARD]: Files were modified during this turn, but no test, build, or verification command has been executed. "
                                "Run a verification step (e.g. compile, run tests, or inspect diff) to verify the changes before concluding.");
                            model_gateway_response_free(&resp);
                            continue;
                        }
                        turn_running = false;
                    }

                    if (resp.has_tool_call) {
                        // The model dispatched one or more tool calls
                        for (size_t k = 0; k < resp.tool_call_count; k++) {
                            ModelParsedToolCall *tc = &resp.tool_calls[k];
                            printf("[Bot Tool Call]: %s(%s)\n", tc->name, tc->arguments_json);

                            // Update Ephemeral Status Message in-place (no chat log pollution)
                            char status_buf[256];
                            snprintf(status_buf, sizeof(status_buf), "⚡ Running `%s`...", tc->name);

                            if (status_msg_id == 0) {
                                status_msg_id = telegram_bot_send_status_message(bot, chat_id_str, status_buf);
                                snprintf(last_status_text, sizeof(last_status_text), "%s", status_buf);
                            } else if (strcmp(last_status_text, status_buf) != 0) {
                                telegram_bot_edit_message(bot, chat_id_str, status_msg_id, status_buf);
                                snprintf(last_status_text, sizeof(last_status_text), "%s", status_buf);
                            }

                            BelyaRegisteredTool *matched = NULL;
                            for (size_t t = 0; t < harness->tool_count; t++) {
                                if (strcmp(harness->tools[t].name, tc->name) == 0) {
                                    matched = &harness->tools[t];
                                    break;
                                }
                            }

                            /* Call-level authorisation: judge the arguments, not
                               just the registry tier. Every tool is registered
                               PERM_ALLOW, so on this path the classifier is the
                               only thing between the model and a root command. */
                            PermTier call_tier = matched
                                ? belya_harness_permission_gate(harness, tc->name, tc->arguments_json)
                                : PERM_TIER_ALLOW;
                            if (!matched || matched->security == PERM_DENY || call_tier == PERM_TIER_DENY) {
                                fprintf(stderr, "[perm] denied tool=%s tier=%s\n",
                                        tc->name, permission_tier_name(call_tier));
                                belya_agent_add_tool_result(harness->agent, tc->id, tc->name, "Error: Tool blocked by security policy.");
                                continue;
                            }

                            if (matched->security == PERM_ASK_USER) {
                                bool permitted = false;
                                if (harness->permission_prompt_fn) {
                                    permitted = harness->permission_prompt_fn(harness, tc->name, tc->arguments_json, harness->permission_userdata);
                                }
                                if (!permitted) {
                                    belya_agent_add_tool_result(harness->agent, tc->id, tc->name, "Error: User denied permission for this tool call.");
                                    continue;
                                }
                            }

                            JsonValue *args_parsed = json_parse(tc->arguments_json);
                            char *obs = NULL;
                            g_active_custom_script_path = matched->custom_script_path;
                            if (matched->mcp_client) {
                                obs = mcp_client_call_tool(matched->mcp_client, tc->name, args_parsed);
                            } else if (matched->callback) {
                                obs = matched->callback(harness->agent, args_parsed);
                            }
                            g_active_custom_script_path = NULL;
                            json_free(args_parsed);

                            char *breaker_alert = NULL;
                            bool tripped = belya_harness_record_tool_observation(harness, tc->name, tc->arguments_json, obs, &breaker_alert);
                            const char *final_obs = tripped ? breaker_alert : belya_tool_result_or_error(obs);

                            bool tool_success = (!tripped && obs && strncmp(obs, "Error:", 6) != 0 && strncmp(obs, "error:", 6) != 0);
                            almaz_agent_record_appraisal(harness->agent, tool_success);

                            belya_agent_add_tool_result(harness->agent, tc->id, tc->name, final_obs);
                            if (breaker_alert) free(breaker_alert);
                            if (obs) free(obs);
                        }
                    }
                    model_gateway_response_free(&resp);

                    // If steps are running out, trigger forced synthesis with tools disabled
                    if (turn_running && (max_steps <= 1 || g_telegram_interrupted)) {
                        telegram_bot_send_chat_action(bot, chat_id_str, "typing");
                        ModelGatewayResponse final_resp = belya_agent_step_forced_text(
                            harness->agent,
                            "Synthesize your complete, detailed answer and findings to the user now without calling any more tools."
                        );
                        if (final_resp.content && strlen(final_resp.content) > 0) {
                            if (final_response_text) free(final_response_text);
                            final_response_text = xstrdup(final_resp.content);
                        }
                        model_gateway_response_free(&final_resp);
                        turn_running = false;
                        break;
                    }
                }

                // Clean up ephemeral status message and send the clean final response
                if (status_msg_id > 0) {
                    telegram_bot_delete_message(bot, chat_id_str, status_msg_id);
                }

                if (final_response_text && strlen(final_response_text) > 0) {
                    telegram_bot_send_chunks(bot, chat_id_str, final_response_text);
                    free(final_response_text);
                } else if (accum_content.len > 0) {
                    telegram_bot_send_chunks(bot, chat_id_str, accum_content.data);
                } else {
                    telegram_bot_send_message(bot, chat_id_str, "✅ Action completed.");
                }
                dyn_str_free(&accum_content);

                // Auto-persist active session to SQLite so conversations survive restarts
                if (harness && harness->agent && harness->agent->db) {
                    belya_agent_save_session(harness->agent, "telegram_active", "Active Telegram Session");
                }

            }
        }
    }
    json_free(poll_resp);
}

    printf("\033[1;33m[Telegram Bot] Service shutting down gracefully.\033[0m\n");
}

void telegram_bot_stop(TelegramBot *bot) {
    if (bot) bot->running = false;
}

void telegram_bot_free(TelegramBot *bot) {
    if (!bot) return;
    if (bot->bot_token) free(bot->bot_token);
    if (bot->allowed_chat_id) free(bot->allowed_chat_id);
    free(bot);
}
