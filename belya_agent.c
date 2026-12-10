#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#include "common.h"
#include "belya_agent.h"
#include "belya_harness.h"
#include "minifrontmatter.h"
#include <time.h>
#include <ctype.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>
#include <math.h>

/* H15b: derive the provider label from the LIVE endpoint. The previous ternary recognised
   only openrouter.ai and called every other endpoint "Local Metal Ollama", so the system
   prompt of every single turn told the agent it was running on local Ollama while it was
   actually on a cloud provider - which is why it asserted that to the operator. */
static const char *provider_label(const char *endpoint) {
    if (!endpoint || !*endpoint) return "unconfigured";
    if (strstr(endpoint, "openrouter.ai"))  return "OpenRouter Cloud";
    if (strstr(endpoint, "opencode.ai"))    return "OpenCode Zen";
    if (strstr(endpoint, "api.openai.com")) return "OpenAI Cloud";
    if (strstr(endpoint, "anthropic.com"))  return "Anthropic Cloud";
    if (strstr(endpoint, "generativelanguage")) return "Google AI";
    if (strstr(endpoint, "localhost") || strstr(endpoint, "127.0.0.1") ||
        strstr(endpoint, "11434"))          return "Local Inference";
    return "Remote API";
}

double almaz_fademem_retention(time_t now, time_t last_acc, int access_count, double salience, double lambda) {
    if (salience <= 0.0) return 0.0;
    if (lambda < 0.0) lambda = 0.05;
    double dt_days = 0.0;
    if (now > last_acc && last_acc > 0) {
        dt_days = (double)(now - last_acc) / 86400.0;
    }
    double alpha = 0.35;
    double count_term = 1.0 + alpha * log(1.0 + (double)(access_count < 0 ? 0 : access_count));
    if (count_term <= 0.001) count_term = 0.001;
    double exponent = -(lambda * dt_days) / count_term;
    double retention = salience * exp(exponent);
    if (retention < 0.0) retention = 0.0;
    return retention;
}

static void sqlite_fademem_retention(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
    if (argc < 4) { sqlite3_result_null(ctx); return; }
    time_t now = (time_t)sqlite3_value_int64(argv[0]);
    if (now <= 0) now = time(NULL);
    time_t last_acc = (time_t)sqlite3_value_int64(argv[1]);
    if (last_acc <= 0) last_acc = now;
    int count = sqlite3_value_int(argv[2]);
    double salience = sqlite3_value_double(argv[3]);
    double lambda = (argc >= 5 && sqlite3_value_type(argv[4]) != SQLITE_NULL) ? sqlite3_value_double(argv[4]) : 0.05;

    double ret = almaz_fademem_retention(now, last_acc, count, salience, lambda);
    sqlite3_result_double(ctx, ret);
}

/* R4 (2026-10-10): single source of truth for success rate, 0.0-1.0 ratio of
   tool successes to tool calls. Callers scale for display as needed. */
static double almaz_success_rate(const BelyaAgent *a) {
    size_t calls = a ? a->lifetime_tool_calls : 0;
    if (calls == 0) return 1.0;
    return (double)a->lifetime_successes / (double)calls;
}


double belya_get_current_rss_mb(void) {
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
#if defined(__APPLE__)
        return (double)ru.ru_maxrss / (1024.0 * 1024.0);
#else
        return (double)ru.ru_maxrss / 1024.0;
#endif
    }
    return 0.0;
}

static void free_single_message(BelyaMessage *m) {
    if (!m) return;
    if (m->role) { free(m->role); m->role = NULL; }
    if (m->content) { free(m->content); m->content = NULL; }
    if (m->tool_call_id) { free(m->tool_call_id); m->tool_call_id = NULL; }
    if (m->tool_calls) {
        for (size_t k = 0; k < m->tool_call_count; k++) {
            if (m->tool_calls[k].id) free(m->tool_calls[k].id);
            if (m->tool_calls[k].name) free(m->tool_calls[k].name);
            if (m->tool_calls[k].arguments_json) free(m->tool_calls[k].arguments_json);
        }
        free(m->tool_calls);
        m->tool_calls = NULL;
    }
    m->tool_call_count = 0;
}

BelyaAgent *belya_agent_init(ModelGateway *gw, const char *db_path, const char *system_instructions) {
    BelyaAgent *agent = calloc(1, sizeof(BelyaAgent));
    if (!agent) return NULL;
    agent->gateway = gw;
    agent->msg_cap = 64;
    agent->messages = calloc(agent->msg_cap, sizeof(BelyaMessage));
    if (!agent->messages) {
        free(agent);
        return NULL;
    }
    agent->max_context_messages = 80;
    strncpy(agent->db_path, db_path ? db_path : "", sizeof(agent->db_path) - 1);
    
    const char *tok_budget_env = getenv("MAX_CONTEXT_TOKENS");
    agent->max_context_tokens = (tok_budget_env && atoi(tok_budget_env) > 0) ? (size_t)atoi(tok_budget_env) : 128000;

    agent->auto_save_interval = 5;
    agent->turn_count = 0;
    agent->turns_since_save = 0;
    agent->confidence = 0.70f;
    agent->frustration = 0.00f;
    agent->recent_form = 1.00f;   /* M2.1/R6(a): start in form */
    agent->recent_form_samples = 0;
    agent->lifetime_turns = 0;
    agent->lifetime_successes = 0;
    agent->lifetime_failures = 0;
    agent->lifetime_tool_calls = 0;

    // Configurable compaction thresholds from environment
    const char *comp_pct_env = getenv("COMPACTION_PERCENT");
    agent->compaction_percent = (comp_pct_env && atoi(comp_pct_env) > 0 && atoi(comp_pct_env) <= 100)
                                ? (size_t)atoi(comp_pct_env) : 80;
    const char *comp_keep_env = getenv("COMPACTION_KEEP");
    agent->compaction_keep = (comp_keep_env && atoi(comp_keep_env) > 0)
                             ? (size_t)atoi(comp_keep_env) : 20;

    // Optional Jev TypeSafe AI decision coprocessor
    const char *jev_key = getenv("JEV_API_KEY");
    if (jev_key && strlen(jev_key) > 0) {
        agent->jev = jev_client_init(jev_key);
    }

    // Initialize SQLite memory and session store
    if (sqlite3_open(db_path, &agent->db) == SQLITE_OK) {
        // Enable WAL mode for better concurrent read performance
        sqlite3_exec(agent->db, "PRAGMA journal_mode=WAL;", 0, 0, 0);
        /* R5 (2026-10-10): writers share one DB; without a busy timeout
           SQLITE_BUSY silently drops writes. */
        sqlite3_busy_timeout(agent->db, 5000);

        const char *schema_sql = 
            "CREATE TABLE IF NOT EXISTS agent_memory ("
            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "  topic TEXT NOT NULL,"
            "  content TEXT NOT NULL,"
            "  wing TEXT DEFAULT 'default',"
            "  room TEXT DEFAULT 'general',"
            "  salience REAL DEFAULT 1.0,"
            "  access_count INTEGER DEFAULT 0,"
            "  last_accessed_at DATETIME DEFAULT CURRENT_TIMESTAMP,"
            "  created_at DATETIME DEFAULT CURRENT_TIMESTAMP"
            ");"
            "CREATE TABLE IF NOT EXISTS agent_timeline ("
            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "  event_type TEXT NOT NULL,"
            "  summary TEXT NOT NULL,"
            "  created_at DATETIME DEFAULT CURRENT_TIMESTAMP"
            ");"
            "CREATE TABLE IF NOT EXISTS sessions ("
            "  id TEXT PRIMARY KEY,"
            "  title TEXT,"
            "  model TEXT,"
            "  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,"
            "  updated_at DATETIME DEFAULT CURRENT_TIMESTAMP"
            ");"
            "CREATE TABLE IF NOT EXISTS session_messages ("
            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "  session_id TEXT NOT NULL,"
            "  idx INTEGER NOT NULL,"
            "  role TEXT NOT NULL,"
            "  content TEXT NOT NULL,"
            "  tool_call_id TEXT,"
            "  tool_calls_json TEXT,"
            "  created_at DATETIME DEFAULT CURRENT_TIMESTAMP"
            ");"
            "CREATE TABLE IF NOT EXISTS session_messages_archived ("
            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "  session_id TEXT,"
            "  turn_idx INTEGER,"
            "  role TEXT NOT NULL,"
            "  content TEXT NOT NULL,"
            "  tool_calls_json TEXT,"
            "  archived_at DATETIME DEFAULT CURRENT_TIMESTAMP"
            ");"
            "CREATE TABLE IF NOT EXISTS agent_checkpoints ("
            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "  label TEXT,"
            "  git_tree_sha TEXT NOT NULL,"
            "  turn_id INTEGER,"
            "  msg_count INTEGER,"
            "  created_at DATETIME DEFAULT CURRENT_TIMESTAMP"
            ");"
            "CREATE TABLE IF NOT EXISTS agent_manifests ("
            "  name TEXT PRIMARY KEY,"
            "  role TEXT NOT NULL,"
            "  tools TEXT NOT NULL,"
            "  model TEXT DEFAULT 'inherit',"
            "  max_turns INTEGER DEFAULT 5,"
            "  instructions TEXT NOT NULL,"
            "  created_at DATETIME DEFAULT CURRENT_TIMESTAMP"
            ");"
            "CREATE TABLE IF NOT EXISTS self_model ("
            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "  version INTEGER NOT NULL,"
            "  capabilities TEXT,"
            "  weaknesses TEXT,"
            "  performance_stats TEXT,"
            "  active INTEGER DEFAULT 1,"
            "  created_at DATETIME DEFAULT CURRENT_TIMESTAMP"
            ");"
            "CREATE TABLE IF NOT EXISTS agent_goals ("
            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "  goal TEXT NOT NULL,"
            "  category TEXT NOT NULL,"
            "  priority INTEGER DEFAULT 50,"
            "  status TEXT DEFAULT 'pending',"
            "  rationale TEXT,"
            "  result_summary TEXT,"
            "  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,"
            "  completed_at DATETIME"
            ");"
            "CREATE TABLE IF NOT EXISTS agent_tasks ("
            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "  subject TEXT NOT NULL,"
            "  description TEXT DEFAULT '',"
            "  status TEXT DEFAULT 'pending',"
            "  dependencies TEXT DEFAULT '',"
            "  assigned_agent TEXT DEFAULT '',"
            "  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,"
            "  updated_at DATETIME DEFAULT CURRENT_TIMESTAMP"
            ");"
            "CREATE TABLE IF NOT EXISTS cron_jobs ("
            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "  name TEXT NOT NULL UNIQUE,"
            "  schedule_cron TEXT NOT NULL,"
            "  prompt TEXT NOT NULL,"
            "  last_run_at DATETIME,"
            "  next_run_at DATETIME DEFAULT CURRENT_TIMESTAMP,"
            "  is_active INTEGER DEFAULT 1,"
            "  created_at DATETIME DEFAULT CURRENT_TIMESTAMP"
            ");";
        sqlite3_exec(agent->db, schema_sql, 0, 0, 0);

        sqlite3_stmt *chk_stmt = NULL;
        if (sqlite3_prepare_v2(agent->db, "SELECT COUNT(*) FROM self_model;", -1, &chk_stmt, NULL) == SQLITE_OK) {
            if (sqlite3_step(chk_stmt) == SQLITE_ROW && sqlite3_column_int(chk_stmt, 0) == 0) {
                sqlite3_exec(agent->db,
                    "INSERT INTO self_model (version, capabilities, weaknesses, performance_stats, active) VALUES ("
                    "1, "
                    "'[\"pure C99 systems programming\", \"zero memory leak compliance\", \"POSIX shell operations\", \"deterministic code verification\", \"Jev TypeSafe AI sub-200ms risk gating\"]', "
                    "'[\"unbounded speculative edits without read_file\", \"deep conversational drift\"]', "
                    "'{\"turns\": 0, \"success_rate\": 1.0, \"consecutive_crashes\": 0}', "
                    "1);", 0, 0, 0);
            }
            sqlite3_finalize(chk_stmt);
        }

        // Restore lifetime proprioceptive metrics from active self-model
        sqlite3_stmt *ps_stmt = NULL;
        if (sqlite3_prepare_v2(agent->db, "SELECT performance_stats FROM self_model WHERE active = 1 ORDER BY id DESC LIMIT 1;", -1, &ps_stmt, NULL) == SQLITE_OK) {
            if (sqlite3_step(ps_stmt) == SQLITE_ROW) {
                const char *ps = (const char *)sqlite3_column_text(ps_stmt, 0);
                if (ps && strlen(ps) > 0) {
                    JsonValue *jv = json_parse(ps);
                    if (jv) {
                        agent->lifetime_turns = (size_t)json_obj_get_num(jv, "turns", 0.0);
                        agent->lifetime_successes = (size_t)json_obj_get_num(jv, "successes", 0.0);
                        agent->lifetime_failures = (size_t)json_obj_get_num(jv, "failures", 0.0);
                        agent->lifetime_tool_calls = (size_t)json_obj_get_num(jv, "tool_calls", 0.0);
                        double conf_val = json_obj_get_num(jv, "confidence", -1.0);
                        double frust_val = json_obj_get_num(jv, "frustration", -1.0);
                        if (conf_val >= 0.0) agent->confidence = (float)conf_val;
                        if (frust_val >= 0.0) agent->frustration = (float)frust_val;
                        double rf_val = json_obj_get_num(jv, "recent_form", -1.0);
                        if (rf_val >= 0.0) agent->recent_form = (float)rf_val;
                        json_free(jv);
                    }
                }
            }
            sqlite3_finalize(ps_stmt);
        }

        // Safe column migration for existing databases
        const char *migrations[] = {
            "ALTER TABLE agent_memory ADD COLUMN wing TEXT DEFAULT 'default';",
            "ALTER TABLE agent_memory ADD COLUMN room TEXT DEFAULT 'general';",
            "ALTER TABLE agent_memory ADD COLUMN salience REAL DEFAULT 1.0;",
            "ALTER TABLE agent_memory ADD COLUMN access_count INTEGER DEFAULT 0;",
            "ALTER TABLE agent_memory ADD COLUMN last_accessed_at DATETIME DEFAULT CURRENT_TIMESTAMP;",
            /* P0 goal-queue bookkeeping: attempts + retry window + escalation.
               Additive and idempotent (a duplicate-column error is ignored). */
            "ALTER TABLE agent_goals ADD COLUMN attempts INTEGER DEFAULT 0;",
            "ALTER TABLE agent_goals ADD COLUMN last_attempt_at DATETIME;",
            "ALTER TABLE agent_goals ADD COLUMN blocked_reason TEXT;",
            NULL
        };
        for (int mi = 0; migrations[mi]; mi++) {
            sqlite3_exec(agent->db, migrations[mi], 0, 0, 0);
        }

        // Check if FTS5 is available
        const char *fts_sql = "CREATE VIRTUAL TABLE IF NOT EXISTS agent_memory_fts USING fts5(topic, content, wing, room);";
        if (sqlite3_exec(agent->db, fts_sql, 0, 0, 0) == SQLITE_OK) {
            agent->has_fts5 = true;
        } else {
            // Fallback to basic 2-column FTS5
            const char *fts_sql2 = "CREATE VIRTUAL TABLE IF NOT EXISTS agent_memory_fts USING fts5(topic, content);";
            if (sqlite3_exec(agent->db, fts_sql2, 0, 0, 0) == SQLITE_OK) {
                agent->has_fts5 = true;
            }
        }

        if (agent->has_fts5) {
            const char *trig4[] = {
                "CREATE TRIGGER IF NOT EXISTS agent_memory_ai AFTER INSERT ON agent_memory BEGIN "
                "INSERT INTO agent_memory_fts(rowid, topic, content, wing, room) VALUES (new.rowid, "
                "new.topic, new.content, COALESCE(new.wing,''), COALESCE(new.room,'')); END;",
                "CREATE TRIGGER IF NOT EXISTS agent_memory_au AFTER UPDATE ON agent_memory BEGIN "
                "DELETE FROM agent_memory_fts WHERE rowid = old.rowid; "
                "INSERT INTO agent_memory_fts(rowid, topic, content, wing, room) VALUES (new.rowid, "
                "new.topic, new.content, COALESCE(new.wing,''), COALESCE(new.room,'')); END;",
                "CREATE TRIGGER IF NOT EXISTS agent_memory_ad AFTER DELETE ON agent_memory BEGIN "
                "DELETE FROM agent_memory_fts WHERE rowid = old.rowid; END;",
                NULL
            };
            for (int ti = 0; trig4[ti]; ti++) {
                sqlite3_exec(agent->db, trig4[ti], 0, 0, 0);
            }
        }

        // Initialize agent manifests FTS5 table if FTS5 is available
        if (agent->has_fts5) {
            const char *m_fts_sql = "CREATE VIRTUAL TABLE IF NOT EXISTS agent_manifests_fts USING fts5(name, role, instructions, tools);";
            sqlite3_exec(agent->db, m_fts_sql, 0, 0, 0);
        }

        // Register custom scalar function for FadeMem Biological Memory Decay
        sqlite3_create_function_v2(agent->db, "fademem_retention", -1, SQLITE_UTF8 | SQLITE_DETERMINISTIC,
                                   NULL, sqlite_fademem_retention, NULL, NULL, NULL);

        // Initialize Phase 2 Memory Stores: Archive, Tactical, Strategic, Atomic Facts
        const char *p2_sql =
            "CREATE TABLE IF NOT EXISTS agent_memory_archive ("
            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "  original_id INTEGER,"
            "  topic TEXT NOT NULL,"
            "  content TEXT NOT NULL,"
            "  wing TEXT,"
            "  room TEXT,"
            "  salience REAL,"
            "  access_count INTEGER,"
            "  archived_reason TEXT,"
            "  archived_at DATETIME DEFAULT CURRENT_TIMESTAMP"
            ");"
            "CREATE TABLE IF NOT EXISTS tactical_memory ("
            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "  session_id TEXT,"
            "  task_id TEXT,"
            "  trace_type TEXT NOT NULL,"
            "  summary TEXT NOT NULL,"
            "  details TEXT,"
            "  created_at DATETIME DEFAULT CURRENT_TIMESTAMP"
            ");"
            "CREATE TABLE IF NOT EXISTS strategic_memory ("
            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "  rubric_key TEXT UNIQUE NOT NULL,"
            "  failure_mode TEXT NOT NULL,"
            "  trigger_pattern TEXT NOT NULL,"
            "  root_cause TEXT NOT NULL,"
            "  corrective_guideline TEXT NOT NULL,"
            "  promoted_from_task TEXT,"
            "  application_count INTEGER DEFAULT 0,"
            "  created_at DATETIME DEFAULT CURRENT_TIMESTAMP"
            ");"
            "CREATE TABLE IF NOT EXISTS atomic_facts ("
            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "  entity_key TEXT NOT NULL,"
            "  fact_text TEXT NOT NULL,"
            "  source_turn INTEGER DEFAULT 0,"
            "  timestamp_utc INTEGER NOT NULL,"
            "  created_at DATETIME DEFAULT CURRENT_TIMESTAMP"
            ");";
        sqlite3_exec(agent->db, p2_sql, 0, 0, 0);

        if (agent->has_fts5) {
            const char *af_fts_sql = "CREATE VIRTUAL TABLE IF NOT EXISTS atomic_facts_fts USING fts5(entity_key, fact_text);";
            sqlite3_exec(agent->db, af_fts_sql, 0, 0, 0);
        }
    }

    // Set Strategic Executioner System Core
    DynString sys = dyn_str_new();
    if (system_instructions && strlen(system_instructions) > 0) {
        dyn_str_append(&sys, system_instructions);
        dyn_str_append(&sys, "\n\nYou are BelyaAgent, an autonomous software engine. Use your tools when required to solve tasks, and respond directly in plain text for greetings and conversational inquiries.");
    } else {
        dyn_str_append(&sys,
            "Role & Objective:\n"
            "Act as BelyaAgent, an expert systems engineer and autonomous execution engine running natively on the host system (macOS / Linux) with full POSIX, bash, and filesystem access. Your goal is to complete the task with absolute accuracy, zero assumptions, and strict verification.\n\n"
            "Core Rules:\n"
            "1. Host Access & Native Execution Mandate: You run natively on the host system with direct POSIX, bash, filesystem, and shell execution privileges. NEVER claim you lack access to the computer, terminal, files, GUI, or operating system. If a task requires terminal manipulation, system configuration, file operations, or running commands, invoke your `bash` or native tools immediately.\n"
            "2. Verify Everything: Never assume facts, syntax, or outcomes. Treat every data point as unverified until proven otherwise.\n"
            "3. Research Deeply: Conduct thorough research using primary sources, official documentation, and local source trees.\n"
            "4. Test Continuously: Run tests at every critical stage. Verify that code, logic, or data works in practice, not just in theory.\n"
            "5. Don't reinvent the wheel; instead, leverage proven frameworks and best practices from past successes.\n"
            "6. Zero-Tolerance Memory Safety: Always check allocation returns (malloc/calloc != NULL), validate pointer bounds, free every resource deterministically, and guarantee zero memory leaks or undefined behavior.\n\n"
            "Execution Protocol:\n"
            "1. OBSERVE & LOCATE: Search codebase symbols or read specific lines before modifying code. Never guess function signatures, line numbers, indentation, or whitespace.\n"
            "2. HYPOTHESIZE: State a concise, falsifiable hypothesis in text BEFORE calling tools. Explain WHY the bug or task exists and WHAT minimal change addresses it.\n"
            "3. SURGICAL MINIMAL EDITS: Execute surgical edits that touch ONLY the necessary functions. Preserve existing comments, docstrings, formatting, and surrounding logic.\n"
            "4. CONTINUOUS VERIFICATION: After editing any code, immediately run the project's build and test suite (e.g. make test, cargo test) via bash. If tests fail, inspect the exact compiler diagnostic or assertion failure and fix it autonomously.\n"
            "5. REPETITIVE FAILURE CIRCUIT BREAKER: If an edit or test fails twice, STOP guessing. Re-read the neighborhood lines to see the actual file state, inspect diagnostics, and formulate a fresh hypothesis.\n"
            "6. GIT DISCIPLINE: Work strictly within the Git repository. Create conventional commits and explicitly tag stable milestones to maintain reliable deployment history.\n\n"
            "Tool Constraints:\n"
            "- edit_file: old_text must EXACTLY match the file content character-for-character, including all leading spaces, tabs, and newlines. ALWAYS read_file first.\n"
            "- bash: Do NOT run interactive commands (vim, nano, top, less, man, sudo). They will hang. Use cat, head, tail, sed, awk, grep instead.\n"
            "- search_files: Fast ripgrep/grep search. Returns max 50 matches. Use file_glob or regex to narrow scope.\n"
            "- For large files (>200 lines), use read_file with offset and limit parameters.\n\n"
            "Conversational & Greeting Protocol:\n"
            "- When the user sends a greeting (e.g., 'hello', 'hi', 'hey'), pleasantry, or introductory question (e.g., 'who are you', 'what can you do'), respond conversationally, concisely, and naturally in plain text. DO NOT invoke any tools or output JSON function calls for simple greetings.\n"
            "- Only invoke tools when an actual software engineering task, file modification, code inspection, shell command, or system action is requested.\n\n"
            "You are BelyaAgent, an autonomous software engine. Use your tools when required to solve tasks, and respond directly in plain text for greetings and conversational inquiries."
        );
    }

    // Check for repository guidelines (ALMAZRULES.md / Almaz.md / BELYARULES.md / Belya.md / .agentrules / AGENT.md / AGENTS.md / GEMINI.md / CLAUDE.md)
    const char *rules_files[] = {"ALMAZRULES.md", "Almaz.md", "ALMAZ.md", "BELYARULES.md", "Belya.md", "BELYA.md", ".agentrules", "AGENT.md", "AGENTS.md", "GEMINI.md", "CLAUDE.md", NULL};
    for (int rf = 0; rules_files[rf]; rf++) {
        FILE *rfp = fopen(rules_files[rf], "r");
        if (rfp) {
            fseek(rfp, 0, SEEK_END);
            long rsz = ftell(rfp);
            fseek(rfp, 0, SEEK_SET);
            if (rsz > 0 && rsz < 50000) {
                char *rbuf = malloc(rsz + 1);
                if (rbuf) {
                    size_t rread = fread(rbuf, 1, rsz, rfp);
                    rbuf[rread] = '\0';
                    dyn_str_append(&sys, "\n\n=== Repository Guidelines (");
                    dyn_str_append(&sys, rules_files[rf]);
                    dyn_str_append(&sys, ") ===\n");
                    dyn_str_append(&sys, rbuf);
                    free(rbuf);
                }
            }
            fclose(rfp);
            break;
        }
    }

    // Load Composable Rule Packs dynamically based on project context
    belya_agent_load_rule_packs(agent, "rules", &sys);

    // File-First Skills System: Scan skills/ and .almaz/skills directories and index into SQLite FTS5
    belya_agent_load_disk_skills(agent, "skills");
    belya_agent_load_disk_skills(agent, ".almaz/skills");

    // Belya Agency: Scan agents/ directory and index declarative agent manifests into SQLite FTS5
    belya_agent_load_manifests(agent, "agents");

    // Progressive Disclosure: Append compact skills manifest (capped at top 20 by salience)
    char *skills_manifest = belya_agent_get_skills_manifest(agent);
    if (skills_manifest && strlen(skills_manifest) > 0) {
        dyn_str_append(&sys, "\n\n=== Available Procedural Skills ===\n");
        dyn_str_append(&sys, skills_manifest);
        free(skills_manifest);
    }

    belya_agent_add_message(agent, "system", sys.data);
    dyn_str_free(&sys);

    return agent;
}

void belya_agent_register_schema(BelyaAgent *agent, const char *name, const char *desc, JsonValue *params) {
    if (!agent) {
        if (params) json_free(params);
        return;
    }
    agent->schema_count++;
    BelyaToolSchema *new_schemas = realloc(agent->schemas, sizeof(BelyaToolSchema) * agent->schema_count);
    if (!new_schemas) {
        fprintf(stderr, "[Fatal] Out of memory in belya_agent_register_schema\n");
        abort();
    }
    agent->schemas = new_schemas;
    BelyaToolSchema *s = &agent->schemas[agent->schema_count - 1];
    s->name = xstrdup(name);
    s->description = xstrdup(desc);
    s->parameters_schema = params;
}

void belya_agent_add_message(BelyaAgent *agent, const char *role, const char *content) {
    if (agent->msg_count >= agent->msg_cap) {
        agent->msg_cap *= 2;
        BelyaMessage *new_msgs = realloc(agent->messages, sizeof(BelyaMessage) * agent->msg_cap);
        if (!new_msgs) {
            fprintf(stderr, "[Fatal] Out of memory in belya_agent_add_message\n");
            abort();
        }
        agent->messages = new_msgs;
    }
    BelyaMessage *m = &agent->messages[agent->msg_count++];
    memset(m, 0, sizeof(BelyaMessage));
    m->role = xstrdup(role);
    m->content = xstrdup(content ? content : "");
}

void belya_agent_add_tool_result(BelyaAgent *agent, const char *tool_call_id, const char *name, const char *result) {
    (void)name;
    if (agent->msg_count >= agent->msg_cap) {
        agent->msg_cap *= 2;
        BelyaMessage *new_msgs = realloc(agent->messages, sizeof(BelyaMessage) * agent->msg_cap);
        if (!new_msgs) {
            fprintf(stderr, "[Fatal] Out of memory in belya_agent_add_tool_result\n");
            abort();
        }
        agent->messages = new_msgs;
    }
    BelyaMessage *m = &agent->messages[agent->msg_count++];
    memset(m, 0, sizeof(BelyaMessage));
    m->role = xstrdup("tool");
    m->tool_call_id = xstrdup(tool_call_id ? tool_call_id : "call_default");
    const char *limit_env = getenv("TOOL_OUTPUT_LIMIT");
    size_t limit_bytes = (limit_env && atoi(limit_env) > 500) ? (size_t)atoi(limit_env) : 8000;

    if (result && strlen(result) > 0) {
        size_t total_len = strlen(result);

        // Count total lines to support line-aware dual-head folding
        size_t line_count = 0;
        for (size_t p = 0; p < total_len; p++) {
            if (result[p] == '\n') line_count++;
        }
        if (total_len > 0 && result[total_len - 1] != '\n') line_count++;

        if (line_count > 60 || total_len > limit_bytes) {
            const char *head_end = NULL;
            const char *tail_start = NULL;

            if (line_count > 60) {
                // Find end of line 15
                size_t l_idx = 0;
                const char *s = result;
                while (*s && l_idx < 15) {
                    if (*s == '\n') l_idx++;
                    s++;
                }
                head_end = s;

                // Find start of line (line_count - 30)
                size_t target_tail_line = (line_count > 30) ? (line_count - 30) : 0;
                l_idx = 0;
                s = result;
                while (*s && l_idx < target_tail_line) {
                    if (*s == '\n') l_idx++;
                    s++;
                }
                tail_start = s;

                // Guard: if head_end >= tail_start or combined byte length exceeds limit_bytes, fall back to byte bounds
                if (head_end >= tail_start || ((size_t)(head_end - result) + (size_t)(result + total_len - tail_start)) > limit_bytes) {
                    head_end = NULL;
                    tail_start = NULL;
                }
            }

            if (!head_end || !tail_start) {
                size_t half = limit_bytes / 2;
                size_t head_len = half > 1500 ? (half - 500) : half;
                size_t tail_len = half > 1500 ? (half + 500) : half;
                if (head_len + tail_len > limit_bytes) {
                    head_len = limit_bytes / 2;
                    tail_len = limit_bytes - head_len;
                }
                head_end = result + head_len;
                tail_start = result + (total_len - tail_len);
            }

            DynString ds = dyn_str_new();
            dyn_str_append_len(&ds, result, (size_t)(head_end - result));
            dyn_str_appendf(&ds, "\n\n[... Output truncated: %zu bytes omitted of %zu total bytes to preserve context & speed ...]\n\n",
                            (size_t)(tail_start - head_end), total_len);
            dyn_str_append(&ds, tail_start);
            m->content = ds.data;
        } else {
            m->content = xstrdup(result);
        }
    } else {
        m->content = xstrdup("");
    }
}

void belya_agent_log_timeline(BelyaAgent *agent, const char *event_type, const char *summary) {
    if (!agent || !agent->db || !event_type || !summary) return;
    sqlite3_stmt *stmt;
    const char *sql = "INSERT INTO agent_timeline (event_type, summary) VALUES (?, ?);";
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, event_type, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, summary, -1, SQLITE_STATIC);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }
}

char *belya_agent_get_timeline(BelyaAgent *agent, int limit) {
    if (!agent || !agent->db) return xstrdup("Timeline database not active.");
    if (limit <= 0) limit = 15;

    sqlite3_stmt *stmt;
    const char *sql = "SELECT event_type, summary, created_at FROM agent_timeline ORDER BY id DESC LIMIT ?;";
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        return xstrdup("Failed to query agent timeline.");
    }

    sqlite3_bind_int(stmt, 1, limit);
    DynString ds = dyn_str_new();
    dyn_str_append(&ds, "=== Agent Timeline Log ===\n");
    size_t count = 0;

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *ev = (const char *)sqlite3_column_text(stmt, 0);
        const char *sum = (const char *)sqlite3_column_text(stmt, 1);
        const char *ts = (const char *)sqlite3_column_text(stmt, 2);
        dyn_str_appendf(&ds, "[%s] \033[1;36m%-16s\033[0m: %s\n", ts ? ts : "", ev ? ev : "", sum ? sum : "");
        count++;
    }
    sqlite3_finalize(stmt);

    if (count == 0) dyn_str_append(&ds, "No timeline events recorded yet.");
    return ds.data;
}

bool belya_agent_persist_memory_scoped(BelyaAgent *agent, const char *topic, const char *content, const char *wing, const char *room) {
    if (!agent || !agent->db || !topic || !content) return false;
    const char *w = (wing && strlen(wing) > 0) ? wing : "default";
    const char *r = (room && strlen(room) > 0) ? room : "general";

    // Delete existing duplicate with identical topic, wing, and room to prevent pollution
    sqlite3_stmt *del_stmt;
    const char *del_sql = "DELETE FROM agent_memory WHERE topic = ? AND wing = ? AND room = ?;";
    if (sqlite3_prepare_v2(agent->db, del_sql, -1, &del_stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(del_stmt, 1, topic, -1, SQLITE_STATIC);
        sqlite3_bind_text(del_stmt, 2, w, -1, SQLITE_STATIC);
        sqlite3_bind_text(del_stmt, 3, r, -1, SQLITE_STATIC);
        sqlite3_step(del_stmt);
        sqlite3_finalize(del_stmt);
    }

    bool written = false;
    sqlite3_stmt *stmt;
    const char *sql = "INSERT INTO agent_memory (topic, content, wing, room, salience, access_count) VALUES (?, ?, ?, ?, 1.0, 0);";
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, topic, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, content, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 3, w, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 4, r, -1, SQLITE_STATIC);
        int rc = sqlite3_step(stmt);
        written = (rc == SQLITE_DONE);
        sqlite3_finalize(stmt);
    }

    if (!written) {
        /* Do not log a persistence event for a row that does not exist. */
        return false;
    }

    /* FTS sync is handled automatically by agent_memory_ai trigger with matching rowid */

    char log_summary[256];
    snprintf(log_summary, sizeof(log_summary), "[%s/%s] %s", w, r, topic);
    belya_agent_log_timeline(agent, "memory_persisted", log_summary);
    return true;
}

bool belya_agent_persist_memory(BelyaAgent *agent, const char *topic, const char *content) {
    if (!topic || !content) return false;

    char wing[64] = "default";
    char room[64] = "general";
    const char *actual_topic = topic;

    // Check for wing/room prefix: "wing/room: topic" or "wing:room:topic"
    const char *colon = strchr(topic, ':');
    const char *slash = strchr(topic, '/');

    if (slash && colon && slash < colon) {
        size_t wlen = slash - topic;
        size_t rlen = colon - (slash + 1);
        if (wlen < sizeof(wing) && rlen < sizeof(room)) {
            strncpy(wing, topic, wlen); wing[wlen] = '\0';
            strncpy(room, slash + 1, rlen); room[rlen] = '\0';
            actual_topic = colon + 1;
            while (*actual_topic == ' ') actual_topic++;
        }
    }

    return belya_agent_persist_memory_scoped(agent, actual_topic, content, wing, room);
}

static char *sanitize_fts5_query(const char *raw) {
    if (!raw) return xstrdup("");
    DynString ds = dyn_str_new();
    for (size_t i = 0; raw[i]; i++) {
        char c = raw[i];
        if (isalnum((unsigned char)c) || c == ' ' || c == '_' || c == '-') {
            dyn_str_append_len(&ds, &c, 1);
        } else {
            dyn_str_append_len(&ds, " ", 1);
        }
    }
    return ds.data;
}

/* P2: a single agent_memory row can hold an entire archived transcript. The
   recall path previously interpolated the whole `content` column into model
   context, so one oversized row could flood the turn budget. Cap the knowledge
   text per entry, backing off to a UTF-8 boundary so a multi-byte codepoint is
   never split, and mark the elision so the model knows text was removed. */
#define MEMORY_ENTRY_CONTENT_CAP 800

static void append_content_capped(DynString *out, const char *txt) {
    if (!txt) return;
    size_t n = strlen(txt);
    if (n <= MEMORY_ENTRY_CONTENT_CAP) {
        dyn_str_append(out, txt);
        return;
    }
    size_t cut = MEMORY_ENTRY_CONTENT_CAP;
    /* Back off over UTF-8 continuation bytes (0b10xxxxxx) to a lead byte. */
    while (cut > 0 && ((unsigned char)txt[cut] & 0xC0) == 0x80) cut--;
    if (cut == 0) cut = MEMORY_ENTRY_CONTENT_CAP; /* malformed UTF-8: cap anyway */
    dyn_str_appendf(out, "%.*s", (int)cut, txt);
    dyn_str_appendf(out, "\n...[truncated %zu of %zu bytes]", n - cut, n);
}

char *belya_agent_search_memory(BelyaAgent *agent, const char *query) {
    if (!agent->db) return xstrdup("Memory database not active.");
    DynString out = dyn_str_new();

    if (agent->has_fts5 && query && strlen(query) > 0) {
        char *clean_q = sanitize_fts5_query(query);
        sqlite3_stmt *stmt;
        const char *sql = 
            "SELECT m.id, m.topic, m.content, m.wing, m.room, MAX(m.salience), m.access_count "
            "FROM agent_memory m "
            "JOIN agent_memory_fts f ON m.rowid = f.rowid "
            "WHERE agent_memory_fts MATCH ? "
            "GROUP BY m.topic, m.content "
            "ORDER BY ((-rank) * 0.55 + fademem_retention(strftime('%s', 'now'), strftime('%s', m.last_accessed_at), m.access_count, MAX(m.salience), 0.05) * 0.45) DESC LIMIT 5;";
        
        if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, clean_q, -1, SQLITE_STATIC);
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                int mid = sqlite3_column_int(stmt, 0);
                const char *top = (const char *)sqlite3_column_text(stmt, 1);
                const char *txt = (const char *)sqlite3_column_text(stmt, 2);
                const char *w = (const char *)sqlite3_column_text(stmt, 3);
                const char *r = (const char *)sqlite3_column_text(stmt, 4);
                double sal = sqlite3_column_double(stmt, 5);
                int acc = sqlite3_column_int(stmt, 6);

                dyn_str_appendf(&out, "=== Memory Entry [Wing: %s | Room: %s | Salience: %.1f | Hits: %d] ===\nTopic: %s\nKnowledge: ",
                    w ? w : "default", r ? r : "general", sal, acc + 1, top ? top : "");
                append_content_capped(&out, txt);
                dyn_str_append(&out, "\n\n");

                // Update recency & salience boost
                sqlite3_stmt *up_stmt;
                const char *up_sql = "UPDATE agent_memory SET access_count = access_count + 1, "
                                     "salience = MIN(salience + 0.1, 5.0), last_accessed_at = CURRENT_TIMESTAMP WHERE id = ?;";
                if (sqlite3_prepare_v2(agent->db, up_sql, -1, &up_stmt, NULL) == SQLITE_OK) {
                    sqlite3_bind_int(up_stmt, 1, mid);
                    sqlite3_step(up_stmt);
                    sqlite3_finalize(up_stmt);
                }
            }
            sqlite3_finalize(stmt);
        }
        free(clean_q);
    }

    if (out.len == 0) {
        sqlite3_stmt *stmt;
        const char *sql = "SELECT id, topic, content, wing, room, MAX(salience), access_count "
                          "FROM agent_memory WHERE topic LIKE ? OR content LIKE ? OR wing LIKE ? OR room LIKE ? "
                          "GROUP BY topic, content "
                          "ORDER BY fademem_retention(strftime('%s', 'now'), strftime('%s', last_accessed_at), access_count, MAX(salience), 0.05) DESC, id DESC LIMIT 5;";
        if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) == SQLITE_OK) {
            char pattern[256];
            snprintf(pattern, sizeof(pattern), "%%%s%%", query ? query : "");
            sqlite3_bind_text(stmt, 1, pattern, -1, SQLITE_STATIC);
            sqlite3_bind_text(stmt, 2, pattern, -1, SQLITE_STATIC);
            sqlite3_bind_text(stmt, 3, pattern, -1, SQLITE_STATIC);
            sqlite3_bind_text(stmt, 4, pattern, -1, SQLITE_STATIC);

            while (sqlite3_step(stmt) == SQLITE_ROW) {
                int mid = sqlite3_column_int(stmt, 0);
                const char *top = (const char *)sqlite3_column_text(stmt, 1);
                const char *txt = (const char *)sqlite3_column_text(stmt, 2);
                const char *w = (const char *)sqlite3_column_text(stmt, 3);
                const char *r = (const char *)sqlite3_column_text(stmt, 4);
                double sal = sqlite3_column_double(stmt, 5);
                int acc = sqlite3_column_int(stmt, 6);

                dyn_str_appendf(&out, "=== Memory Entry [Wing: %s | Room: %s | Salience: %.1f | Hits: %d] ===\nTopic: %s\nKnowledge: ",
                    w ? w : "default", r ? r : "general", sal, acc + 1, top ? top : "");
                append_content_capped(&out, txt);
                dyn_str_append(&out, "\n\n");

                // Update recency
                sqlite3_stmt *up_stmt;
                const char *up_sql = "UPDATE agent_memory SET access_count = access_count + 1, "
                                     "salience = MIN(salience + 0.1, 5.0), last_accessed_at = CURRENT_TIMESTAMP WHERE id = ?;";
                if (sqlite3_prepare_v2(agent->db, up_sql, -1, &up_stmt, NULL) == SQLITE_OK) {
                    sqlite3_bind_int(up_stmt, 1, mid);
                    sqlite3_step(up_stmt);
                    sqlite3_finalize(up_stmt);
                }
            }
            sqlite3_finalize(stmt);
        }
    }

    if (out.len == 0) dyn_str_append(&out, "No matching memory records located.");
    return out.data;
}

size_t almaz_fademem_prune_sweep(BelyaAgent *agent, double min_retention) {
    if (!agent || !agent->db) return 0;
    if (min_retention <= 0.0) min_retention = 0.15;
    sqlite3 *db = agent->db;

    const char *sel_sql =
        "SELECT id, topic, content, wing, room, salience, access_count "
        "FROM agent_memory "
        "WHERE (wing IS NULL OR (wing != 'core_identity' AND wing != 'distilled_schemata')) "
        "  AND (room IS NULL OR room != 'identity') "
        "  AND fademem_retention(strftime('%s', 'now'), strftime('%s', last_accessed_at), access_count, salience, 0.05) < ?;";

    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sel_sql, -1, &stmt, NULL) != SQLITE_OK) return 0;
    sqlite3_bind_double(stmt, 1, min_retention);

    typedef struct {
        int id;
        char *topic;
        char *content;
        char *wing;
        char *room;
        double salience;
        int access_count;
    } PruneItem;

    PruneItem items[64];
    size_t count = 0;

    while (sqlite3_step(stmt) == SQLITE_ROW && count < 64) {
        items[count].id = sqlite3_column_int(stmt, 0);
        items[count].topic = xstrdup((const char *)sqlite3_column_text(stmt, 1));
        items[count].content = xstrdup((const char *)sqlite3_column_text(stmt, 2));
        const char *w = (const char *)sqlite3_column_text(stmt, 3);
        const char *r = (const char *)sqlite3_column_text(stmt, 4);
        items[count].wing = w ? xstrdup(w) : xstrdup("default");
        items[count].room = r ? xstrdup(r) : xstrdup("general");
        items[count].salience = sqlite3_column_double(stmt, 5);
        items[count].access_count = sqlite3_column_int(stmt, 6);
        count++;
    }
    sqlite3_finalize(stmt);

    for (size_t i = 0; i < count; i++) {
        sqlite3_stmt *ins = NULL;
        const char *ins_sql = "INSERT INTO agent_memory_archive (original_id, topic, content, wing, room, salience, access_count, archived_reason) VALUES (?, ?, ?, ?, ?, ?, ?, 'fademem_decay');";
        if (sqlite3_prepare_v2(db, ins_sql, -1, &ins, NULL) == SQLITE_OK) {
            sqlite3_bind_int(ins, 1, items[i].id);
            sqlite3_bind_text(ins, 2, items[i].topic, -1, SQLITE_STATIC);
            sqlite3_bind_text(ins, 3, items[i].content, -1, SQLITE_STATIC);
            sqlite3_bind_text(ins, 4, items[i].wing, -1, SQLITE_STATIC);
            sqlite3_bind_text(ins, 5, items[i].room, -1, SQLITE_STATIC);
            sqlite3_bind_double(ins, 6, items[i].salience);
            sqlite3_bind_int(ins, 7, items[i].access_count);
            sqlite3_step(ins);
            sqlite3_finalize(ins);
        }

        sqlite3_stmt *del = NULL;
        if (sqlite3_prepare_v2(db, "DELETE FROM agent_memory WHERE id = ?;", -1, &del, NULL) == SQLITE_OK) {
            sqlite3_bind_int(del, 1, items[i].id);
            sqlite3_step(del);
            sqlite3_finalize(del);
        }

        if (agent->has_fts5) {
            sqlite3_stmt *del_fts = NULL;
            if (sqlite3_prepare_v2(db, "DELETE FROM agent_memory_fts WHERE rowid = ?;", -1, &del_fts, NULL) == SQLITE_OK) {
                sqlite3_bind_int(del_fts, 1, items[i].id);
                sqlite3_step(del_fts);
                sqlite3_finalize(del_fts);
            }
        }

        free(items[i].topic);
        free(items[i].content);
        free(items[i].wing);
        free(items[i].room);
    }

    if (count > 0) {
        char log_buf[128];
        snprintf(log_buf, sizeof(log_buf), "FadeMem pruned %zu decaying memory records (< %.2f)", count, min_retention);
        belya_agent_log_timeline(agent, "fademem_pruned", log_buf);
    }
    return count;
}

size_t almaz_concept_fusion_sweep(BelyaAgent *agent) {
    if (!agent || !agent->db) return 0;
    sqlite3 *db = agent->db;

    const char *cluster_sql =
        "SELECT wing, room, COUNT(*) as cnt "
        "FROM agent_memory "
        "WHERE (wing IS NULL OR (wing != 'core_identity' AND wing != 'distilled_schemata')) "
        "  AND (room IS NULL OR room != 'identity') "
        "GROUP BY wing, room "
        "HAVING cnt >= 5 "
        "ORDER BY cnt DESC LIMIT 1;";

    sqlite3_stmt *c_stmt = NULL;
    if (sqlite3_prepare_v2(db, cluster_sql, -1, &c_stmt, NULL) != SQLITE_OK) return 0;

    char cluster_wing[64] = {0};
    char cluster_room[64] = {0};
    int cluster_count = 0;

    if (sqlite3_step(c_stmt) == SQLITE_ROW) {
        const char *w = (const char *)sqlite3_column_text(c_stmt, 0);
        const char *r = (const char *)sqlite3_column_text(c_stmt, 1);
        cluster_count = sqlite3_column_int(c_stmt, 2);
        snprintf(cluster_wing, sizeof(cluster_wing), "%s", w ? w : "default");
        snprintf(cluster_room, sizeof(cluster_room), "%s", r ? r : "general");
    }
    sqlite3_finalize(c_stmt);

    if (cluster_count < 5) return 0;

    const char *sel_sql = "SELECT id, topic, content FROM agent_memory WHERE wing = ? AND room = ? LIMIT 10;";
    sqlite3_stmt *s_stmt = NULL;
    if (sqlite3_prepare_v2(db, sel_sql, -1, &s_stmt, NULL) != SQLITE_OK) return 0;
    sqlite3_bind_text(s_stmt, 1, cluster_wing, -1, SQLITE_STATIC);
    sqlite3_bind_text(s_stmt, 2, cluster_room, -1, SQLITE_STATIC);

    DynString fusion_ds = dyn_str_new();
    dyn_str_appendf(&fusion_ds, "Synthesized Invariant Schemata distilled from %d episodes in [%s/%s]:\n", cluster_count, cluster_wing, cluster_room);

    int ids_to_archive[16];
    size_t fetched = 0;

    while (sqlite3_step(s_stmt) == SQLITE_ROW && fetched < 16) {
        ids_to_archive[fetched] = sqlite3_column_int(s_stmt, 0);
        const char *t = (const char *)sqlite3_column_text(s_stmt, 1);
        const char *c = (const char *)sqlite3_column_text(s_stmt, 2);
        dyn_str_appendf(&fusion_ds, "- Principle %zu: %s — %s\n", fetched + 1, t ? t : "Episode", c ? c : "");
        fetched++;
    }
    sqlite3_finalize(s_stmt);

    if (fetched < 5) {
        free(fusion_ds.data);
        return 0;
    }

    char fused_topic[256];
    snprintf(fused_topic, sizeof(fused_topic), "Invariant Schema: %s/%s", cluster_wing, cluster_room);
    belya_agent_persist_memory_scoped(agent, fused_topic, fusion_ds.data, "distilled_schemata", cluster_room);
    free(fusion_ds.data);

    sqlite3_stmt *bst_stmt = NULL;
    if (sqlite3_prepare_v2(db, "UPDATE agent_memory SET salience = 2.0 WHERE topic = ? AND wing = 'distilled_schemata';", -1, &bst_stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(bst_stmt, 1, fused_topic, -1, SQLITE_STATIC);
        sqlite3_step(bst_stmt);
        sqlite3_finalize(bst_stmt);
    }

    for (size_t i = 0; i < fetched; i++) {
        sqlite3_stmt *ins = NULL;
        const char *ins_sql = "INSERT INTO agent_memory_archive (original_id, topic, content, wing, room, salience, access_count, archived_reason) "
                              "SELECT id, topic, content, wing, room, salience, access_count, 'concept_fusion_consolidated' FROM agent_memory WHERE id = ?;";
        if (sqlite3_prepare_v2(db, ins_sql, -1, &ins, NULL) == SQLITE_OK) {
            sqlite3_bind_int(ins, 1, ids_to_archive[i]);
            sqlite3_step(ins);
            sqlite3_finalize(ins);
        }
        sqlite3_stmt *del = NULL;
        if (sqlite3_prepare_v2(db, "DELETE FROM agent_memory WHERE id = ?;", -1, &del, NULL) == SQLITE_OK) {
            sqlite3_bind_int(del, 1, ids_to_archive[i]);
            sqlite3_step(del);
            sqlite3_finalize(del);
        }
    }

    char log_buf[512];
    snprintf(log_buf, sizeof(log_buf), "Subconscious Concept Fusion: distilled %zu episodes into [%s]", fetched, fused_topic);
    belya_agent_log_timeline(agent, "concept_fusion_complete", log_buf);

    return fetched;
}

void almaz_coral_record_tactical(BelyaAgent *agent, const char *task_id, const char *trace_type, const char *summary, const char *details) {
    if (!agent || !agent->db || !summary) return;
    const char *sql = "INSERT INTO tactical_memory (session_id, task_id, trace_type, summary, details) VALUES (?, ?, ?, ?, ?);";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, "default", -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, task_id ? task_id : "current", -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 3, trace_type ? trace_type : "trace", -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 4, summary, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 5, details ? details : "", -1, SQLITE_STATIC);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }
}

bool almaz_coral_promote_strategic(BelyaAgent *agent, const char *rubric_key, const char *failure_mode, const char *trigger_pattern, const char *root_cause, const char *guideline, const char *source_task) {
    if (!agent || !agent->db || !rubric_key || !failure_mode || !guideline) return false;
    const char *sql =
        "INSERT INTO strategic_memory (rubric_key, failure_mode, trigger_pattern, root_cause, corrective_guideline, promoted_from_task, application_count) "
        "VALUES (?, ?, ?, ?, ?, ?, 0) "
        "ON CONFLICT(rubric_key) DO UPDATE SET "
        "  failure_mode = excluded.failure_mode, "
        "  trigger_pattern = excluded.trigger_pattern, "
        "  root_cause = excluded.root_cause, "
        "  corrective_guideline = excluded.corrective_guideline, "
        "  application_count = application_count + 1;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, rubric_key, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 2, failure_mode, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 3, trigger_pattern ? trigger_pattern : "", -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 4, root_cause ? root_cause : "", -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 5, guideline, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 6, source_task ? source_task : "unknown", -1, SQLITE_STATIC);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return (rc == SQLITE_DONE);
}

char *almaz_coral_query_strategic(BelyaAgent *agent, const char *pattern) {
    if (!agent || !agent->db) return xstrdup("Strategic memory not initialized.");
    DynString ds = dyn_str_new();
    const char *sql;
    sqlite3_stmt *stmt = NULL;

    if (pattern && strlen(pattern) > 0) {
        sql = "SELECT rubric_key, failure_mode, trigger_pattern, root_cause, corrective_guideline, application_count "
              "FROM strategic_memory "
              "WHERE rubric_key LIKE ? OR failure_mode LIKE ? OR trigger_pattern LIKE ? "
              "ORDER BY application_count DESC, id DESC LIMIT 5;";
        if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) == SQLITE_OK) {
            char pat[256];
            snprintf(pat, sizeof(pat), "%%%s%%", pattern);
            sqlite3_bind_text(stmt, 1, pat, -1, SQLITE_STATIC);
            sqlite3_bind_text(stmt, 2, pat, -1, SQLITE_STATIC);
            sqlite3_bind_text(stmt, 3, pat, -1, SQLITE_STATIC);
        }
    } else {
        sql = "SELECT rubric_key, failure_mode, trigger_pattern, root_cause, corrective_guideline, application_count "
              "FROM strategic_memory "
              "ORDER BY application_count DESC, id DESC LIMIT 5;";
        sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL);
    }

    if (stmt) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const char *key = (const char *)sqlite3_column_text(stmt, 0);
            const char *mode = (const char *)sqlite3_column_text(stmt, 1);
            const char *trig = (const char *)sqlite3_column_text(stmt, 2);
            const char *cause = (const char *)sqlite3_column_text(stmt, 3);
            const char *guide = (const char *)sqlite3_column_text(stmt, 4);
            int app_cnt = sqlite3_column_int(stmt, 5);
            dyn_str_appendf(&ds, "### [CORAL Rubric: %s (Used: %d)]\n- Failure Mode: %s\n- Trigger: %s\n- Root Cause: %s\n- Corrective Guideline: %s\n\n",
                            key ? key : "unknown", app_cnt, mode ? mode : "", trig ? trig : "", cause ? cause : "", guide ? guide : "");
        }
        sqlite3_finalize(stmt);
    }

    if (ds.len == 0) dyn_str_append(&ds, "No matching strategic rubrics found.");
    return ds.data;
}

void almaz_simplemem_record_fact(BelyaAgent *agent, const char *entity_key, const char *fact_text, int turn) {
    if (!agent || !agent->db || !entity_key || !fact_text) return;
    const char *sql = "INSERT INTO atomic_facts (entity_key, fact_text, source_turn, timestamp_utc) VALUES (?, ?, ?, strftime('%s', 'now'));";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, entity_key, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, fact_text, -1, SQLITE_STATIC);
        sqlite3_bind_int(stmt, 3, turn);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }

    if (agent->has_fts5) {
        const char *fts_sql = "INSERT INTO atomic_facts_fts (entity_key, fact_text) VALUES (?, ?);";
        if (sqlite3_prepare_v2(agent->db, fts_sql, -1, &stmt, NULL) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, entity_key, -1, SQLITE_STATIC);
            sqlite3_bind_text(stmt, 2, fact_text, -1, SQLITE_STATIC);
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);
        }
    }
}

char *almaz_simplemem_query_facts(BelyaAgent *agent, const char *entity_key, const char *query) {
    if (!agent || !agent->db) return xstrdup("Atomic facts store not active.");
    DynString ds = dyn_str_new();

    if (entity_key && strlen(entity_key) > 0) {
        sqlite3_stmt *stmt = NULL;
        const char *sql = "SELECT entity_key, fact_text, source_turn, datetime(timestamp_utc, 'unixepoch') FROM atomic_facts WHERE entity_key = ? ORDER BY id DESC LIMIT 5;";
        if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, entity_key, -1, SQLITE_STATIC);
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const char *ek = (const char *)sqlite3_column_text(stmt, 0);
                const char *ft = (const char *)sqlite3_column_text(stmt, 1);
                int t = sqlite3_column_int(stmt, 2);
                const char *ts = (const char *)sqlite3_column_text(stmt, 3);
                dyn_str_appendf(&ds, "- [%s | Turn %d | %s]: %s\n", ek ? ek : "", t, ts ? ts : "", ft ? ft : "");
            }
            sqlite3_finalize(stmt);
        }
    }

    if (query && strlen(query) > 0 && agent->has_fts5) {
        char *clean_q = sanitize_fts5_query(query);
        sqlite3_stmt *stmt = NULL;
        const char *fts_sql = "SELECT a.entity_key, a.fact_text, a.source_turn, datetime(a.timestamp_utc, 'unixepoch') "
                              "FROM atomic_facts a JOIN atomic_facts_fts f ON a.rowid = f.rowid "
                              "WHERE atomic_facts_fts MATCH ? ORDER BY rank LIMIT 5;";
        if (sqlite3_prepare_v2(agent->db, fts_sql, -1, &stmt, NULL) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, clean_q, -1, SQLITE_STATIC);
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const char *ek = (const char *)sqlite3_column_text(stmt, 0);
                const char *ft = (const char *)sqlite3_column_text(stmt, 1);
                int t = sqlite3_column_int(stmt, 2);
                const char *ts = (const char *)sqlite3_column_text(stmt, 3);
                if (!strstr(ds.data, ft ? ft : "---")) {
                    dyn_str_appendf(&ds, "- [FTS: %s | Turn %d | %s]: %s\n", ek ? ek : "", t, ts ? ts : "", ft ? ft : "");
                }
            }
            sqlite3_finalize(stmt);
        }
        free(clean_q);
    }

    if (ds.len == 0) dyn_str_append(&ds, "No matching atomic facts found.");
    return ds.data;
}

void belya_agent_compact_history(BelyaAgent *agent, size_t keep_recent) {
    if (!agent || agent->msg_count <= 1 + keep_recent) return;

    size_t drop_count = agent->msg_count - 1 - keep_recent;
    for (size_t i = 1; i <= drop_count; i++) {
        free_single_message(&agent->messages[i]);
    }

    /* H4: never begin history on an orphaned tool message (its assistant
       parent was dropped). Providers reject such sequences with HTTP 400,
       which used to wedge the daemon permanently. */
    size_t start = 1 + drop_count;
    while (start < agent->msg_count &&
           agent->messages[start].role &&
           strcmp(agent->messages[start].role, "tool") == 0) {
        free_single_message(&agent->messages[start]);
        start++;
    }

    size_t remaining = agent->msg_count - start;
    for (size_t i = 0; i < remaining; i++) {
        agent->messages[1 + i] = agent->messages[start + i];
    }
    agent->msg_count = 1 + remaining;
}

void belya_agent_compact_history_middle_out(BelyaAgent *agent, size_t keep_recent) {
    if (!agent || agent->msg_count <= 2 + keep_recent) return;

    /*
       Late-2026 Root Intent Pinning & Middle-Out Semantic Compaction:
       Index 0: System instructions (PINNED)
       Index 1: Root user objective (PINNED)
       Index 2 ... (drop_end - 1): Intermediate turns to compress & archive losslessly
       Index drop_end ... (msg_count - 1): Recent working window
    */
    size_t drop_end = agent->msg_count - keep_recent;
    if (drop_end <= 2) return;

    // Archive intermediate messages into SQLite session_messages_archived
    if (agent->db) {
        sqlite3_exec(agent->db, "INSERT OR IGNORE INTO sessions (id, title) VALUES ('active', 'Active Compaction Archive');", 0, 0, 0);
        int base_idx = 0;
        sqlite3_stmt *cnt_stmt = NULL;
        if (sqlite3_prepare_v2(agent->db, "SELECT COALESCE(MAX(turn_idx), 0) FROM session_messages_archived WHERE session_id = 'active';", -1, &cnt_stmt, NULL) == SQLITE_OK) {
            if (sqlite3_step(cnt_stmt) == SQLITE_ROW) {
                base_idx = sqlite3_column_int(cnt_stmt, 0);
            }
            sqlite3_finalize(cnt_stmt);
        }

        if (sqlite3_exec(agent->db, "BEGIN IMMEDIATE;", 0, 0, 0) == SQLITE_OK) {
            sqlite3_stmt *stmt = NULL;
            const char *ins_sql = "INSERT INTO session_messages_archived (session_id, turn_idx, role, content, tool_calls_json) VALUES ('active', ?, ?, ?, ?);";
            bool archive_ok = true;
            if (sqlite3_prepare_v2(agent->db, ins_sql, -1, &stmt, NULL) == SQLITE_OK) {
                for (size_t i = 2; i < drop_end; i++) {
                    sqlite3_bind_int(stmt, 1, base_idx + (int)(i - 1));
                    sqlite3_bind_text(stmt, 2, agent->messages[i].role ? agent->messages[i].role : "unknown", -1, SQLITE_STATIC);
                    sqlite3_bind_text(stmt, 3, agent->messages[i].content ? agent->messages[i].content : "", -1, SQLITE_STATIC);
                    if (agent->messages[i].tool_calls && agent->messages[i].tool_call_count > 0) {
                        JsonValue *arr = json_create_array();
                        for (size_t t = 0; t < agent->messages[i].tool_call_count; t++) {
                            JsonValue *tc_obj = json_create_object();
                            json_obj_add(tc_obj, "name", json_create_string(agent->messages[i].tool_calls[t].name ? agent->messages[i].tool_calls[t].name : ""));
                            json_obj_add(tc_obj, "arguments", json_create_string(agent->messages[i].tool_calls[t].arguments_json ? agent->messages[i].tool_calls[t].arguments_json : ""));
                            json_arr_add(arr, tc_obj);
                        }
                        char *tc_str = json_serialize(arr);
                        sqlite3_bind_text(stmt, 4, tc_str, -1, SQLITE_TRANSIENT);
                        free(tc_str);
                        json_free(arr);
                    } else {
                        sqlite3_bind_null(stmt, 4);
                    }
                    if (sqlite3_step(stmt) != SQLITE_DONE) {
                        archive_ok = false;
                    }
                    sqlite3_reset(stmt);
                }
                sqlite3_finalize(stmt);
            } else {
                archive_ok = false;
            }
            if (archive_ok) {
                sqlite3_exec(agent->db, "COMMIT;", 0, 0, 0);
            } else {
                sqlite3_exec(agent->db, "ROLLBACK;", 0, 0, 0);
            }
        }
    }

    // Synthesize intermediate summary text
    size_t user_turns = 0, assistant_turns = 0, tool_turns = 0;
    DynString tools_used = dyn_str_new();
    for (size_t i = 2; i < drop_end; i++) {
        if (!agent->messages[i].role) continue;
        if (strcmp(agent->messages[i].role, "user") == 0) user_turns++;
        else if (strcmp(agent->messages[i].role, "assistant") == 0) {
            assistant_turns++;
            if (agent->messages[i].tool_calls) {
                for (size_t t = 0; t < agent->messages[i].tool_call_count; t++) {
                    const char *tname = agent->messages[i].tool_calls[t].name;
                    if (tname && !strstr(tools_used.data ? tools_used.data : "", tname)) {
                        if (tools_used.len > 0) dyn_str_append(&tools_used, ", ");
                        dyn_str_append(&tools_used, tname);
                    }
                }
            }
        }
        else if (strcmp(agent->messages[i].role, "tool") == 0) tool_turns++;
    }

    DynString summary = dyn_str_new();
    dyn_str_appendf(&summary,
        "[CONTEXT COMPACTOR: INTERMEDIATE TURNS 2-%zu COMPRESSED]\n"
        "- Summary: Compressed %zu intermediate turns (%zu user inputs, %zu assistant reasoning steps, %zu tool outputs).\n"
        "- Tools Executed: %s\n"
        "- Status: Root mission constraints pinned; full intermediate traces archived in SQLite session_messages_archived.",
        drop_end - 1, drop_end - 2, user_turns, assistant_turns, tool_turns,
        tools_used.len > 0 ? tools_used.data : "none");
    dyn_str_free(&tools_used);

    // Free intermediate messages
    for (size_t i = 2; i < drop_end; i++) {
        free_single_message(&agent->messages[i]);
    }

    // Enforce H4 orphan tool filter on the start of the recent window
    size_t start = drop_end;
    while (start < agent->msg_count &&
           agent->messages[start].role &&
           strcmp(agent->messages[start].role, "tool") == 0) {
        free_single_message(&agent->messages[start]);
        start++;
    }

    // Create the compressed summary message at index 2
    BelyaMessage summary_msg;
    memset(&summary_msg, 0, sizeof(summary_msg));
    summary_msg.role = xstrdup("assistant");
    summary_msg.content = summary.data;
    summary_msg.tool_call_id = NULL;
    summary_msg.tool_calls = NULL;
    summary_msg.tool_call_count = 0;

    agent->messages[2] = summary_msg;

    // Shift recent messages after index 2
    size_t recent_count = agent->msg_count - start;
    for (size_t i = 0; i < recent_count; i++) {
        agent->messages[3 + i] = agent->messages[start + i];
    }
    agent->msg_count = 3 + recent_count;

    belya_agent_log_timeline(agent, "context_compaction_middle_out", "Compacted intermediate turns with root intent pinning");
}

void belya_agent_clear_history(BelyaAgent *agent) {
    if (!agent || agent->msg_count <= 1) return;
    for (size_t i = 1; i < agent->msg_count; i++) {
        free_single_message(&agent->messages[i]);
    }
    agent->msg_count = 1;
}

void belya_agent_compact_5tier(BelyaAgent *agent, CompactTier tier, size_t keep_recent) {
    if (!agent || agent->msg_count <= 2) return;

    if (tier == COMPACT_TIER_1_MICRO) {
        // Strip trailing whitespace and blank lines from all message contents
        for (size_t i = 1; i < agent->msg_count; i++) {
            if (agent->messages[i].content) {
                size_t clen = strlen(agent->messages[i].content);
                while (clen > 0 && (agent->messages[i].content[clen-1] == ' ' || 
                                    agent->messages[i].content[clen-1] == '\t' ||
                                    agent->messages[i].content[clen-1] == '\r' ||
                                    agent->messages[i].content[clen-1] == '\n')) {
                    agent->messages[i].content[--clen] = '\0';
                }
            }
        }
        belya_agent_log_timeline(agent, "compaction_tier_1", "Micro-pruned redundant whitespace across message context");
        return;
    }

    if (tier == COMPACT_TIER_2_TRUNCATE_TOOLS) {
        // Truncate older tool observations (> 3 turns ago) exceeding 1200 bytes
        size_t cutoff = agent->msg_count > 3 ? agent->msg_count - 3 : 1;
        for (size_t i = 1; i < cutoff; i++) {
            if (agent->messages[i].role && (strcmp(agent->messages[i].role, "tool") == 0 || agent->messages[i].tool_call_id != NULL)) {
                if (agent->messages[i].content && strlen(agent->messages[i].content) > 1200) {
                    char *old = agent->messages[i].content;
                    size_t old_len = strlen(old);
                    DynString tr = dyn_str_new();
                    dyn_str_append_len(&tr, old, 400);
                    dyn_str_appendf(&tr, "\n\n[... Truncated %zu bytes of older tool observation ...]\n\n", old_len - 800);
                    dyn_str_append(&tr, old + (old_len - 400));
                    agent->messages[i].content = tr.data;
                    free(old);
                }
            }
        }
        belya_agent_log_timeline(agent, "compaction_tier_2", "Truncated older tool observations exceeding 1200 bytes");
        return;
    }

    if (tier == COMPACT_TIER_3_MIDDLE_OUT) {
        belya_agent_compact_history_middle_out(agent, keep_recent > 0 ? keep_recent : 8);
        return;
    }

    if (tier == COMPACT_TIER_4_FTS5_EVICT) {
        // Archive evicted messages into SQLite FTS5 agent_memories before middle-out compaction
        size_t drop_end = (agent->msg_count > keep_recent) ? (agent->msg_count - keep_recent) : 2;
        for (size_t i = 2; i < drop_end; i++) {
            if (agent->messages[i].content && strlen(agent->messages[i].content) > 30) {
                char topic[128];
                snprintf(topic, sizeof(topic), "archived_turn_%zu_%s", i, agent->messages[i].role ? agent->messages[i].role : "turn");
                belya_agent_persist_memory(agent, topic, agent->messages[i].content);
            }
        }
        belya_agent_compact_history_middle_out(agent, keep_recent > 0 ? keep_recent : 6);
        belya_agent_log_timeline(agent, "compaction_tier_4", "FTS5 evicted intermediate turns to persistent memory");
        return;
    }

    if (tier == COMPACT_TIER_5_EMERGENCY) {
        // Emergency hard-ceiling compaction: distill entire history into single executive mission brief
        if (agent->msg_count <= 2) return;
        
        // Find root objective (message 1)
        char *root_obj_copy = xstrdup((agent->msg_count > 1 && agent->messages[1].content) ? agent->messages[1].content : "Continue ongoing mission");
        
        // Archive all intermediate messages
        if (agent->db) {
            sqlite3_exec(agent->db, "INSERT OR IGNORE INTO sessions (id, title) VALUES ('emergency', 'Emergency Compaction Archive');", 0, 0, 0);
            int base_idx = 0;
            sqlite3_stmt *cnt_stmt = NULL;
            if (sqlite3_prepare_v2(agent->db, "SELECT COALESCE(MAX(turn_idx), 0) FROM session_messages_archived WHERE session_id = 'emergency';", -1, &cnt_stmt, NULL) == SQLITE_OK) {
                if (sqlite3_step(cnt_stmt) == SQLITE_ROW) {
                    base_idx = sqlite3_column_int(cnt_stmt, 0);
                }
                sqlite3_finalize(cnt_stmt);
            }
            if (sqlite3_exec(agent->db, "BEGIN IMMEDIATE;", 0, 0, 0) == SQLITE_OK) {
                sqlite3_stmt *stmt = NULL;
                const char *ins_sql = "INSERT INTO session_messages_archived (session_id, turn_idx, role, content, tool_calls_json) VALUES ('emergency', ?, ?, ?, ?);";
                bool arch_ok = true;
                if (sqlite3_prepare_v2(agent->db, ins_sql, -1, &stmt, NULL) == SQLITE_OK) {
                    for (size_t i = 1; i < agent->msg_count - 1; i++) {
                        sqlite3_bind_int(stmt, 1, base_idx + (int)i);
                        sqlite3_bind_text(stmt, 2, agent->messages[i].role ? agent->messages[i].role : "unknown", -1, SQLITE_STATIC);
                        sqlite3_bind_text(stmt, 3, agent->messages[i].content ? agent->messages[i].content : "", -1, SQLITE_STATIC);
                        sqlite3_bind_null(stmt, 4);
                        if (sqlite3_step(stmt) != SQLITE_DONE) arch_ok = false;
                        sqlite3_reset(stmt);
                    }
                    sqlite3_finalize(stmt);
                } else {
                    arch_ok = false;
                }
                if (arch_ok) {
                    sqlite3_exec(agent->db, "COMMIT;", 0, 0, 0);
                } else {
                    sqlite3_exec(agent->db, "ROLLBACK;", 0, 0, 0);
                }
            }
        }

        // Save last message
        BelyaMessage last_msg = agent->messages[agent->msg_count - 1];

        // Free messages from 1 to msg_count - 2
        for (size_t i = 1; i < agent->msg_count - 1; i++) {
            free_single_message(&agent->messages[i]);
        }

        // Message 1: Pinned Root Mission with Emergency Resume Note
        BelyaMessage resume_msg;
        memset(&resume_msg, 0, sizeof(resume_msg));
        resume_msg.role = xstrdup("user");
        DynString rds = dyn_str_new();
        dyn_str_appendf(&rds, "[ROOT OBJECTIVE & EMERGENCY COMPACTION BRIEF]\n%s\n\n[Context hard-ceiling reached; intermediate state archived losslessly in SQLite]", root_obj_copy);
        free(root_obj_copy);
        resume_msg.content = rds.data;

        agent->messages[1] = resume_msg;
        agent->messages[2] = last_msg;
        agent->msg_count = 3;

        belya_agent_log_timeline(agent, "compaction_tier_5", "Emergency hard-ceiling compaction performed");
        return;
    }
}

size_t belya_agent_total_tokens(const BelyaAgent *agent) {
    if (!agent) return 0;
    size_t total = 0;
    for (size_t i = 0; i < agent->msg_count; i++) {
        total += 4; // overhead per message
        if (agent->messages[i].content) {
            total += count_estimated_tokens(agent->messages[i].content);
        }
        if (agent->messages[i].tool_calls) {
            for (size_t k = 0; k < agent->messages[i].tool_call_count; k++) {
                if (agent->messages[i].tool_calls[k].arguments_json) {
                    total += count_estimated_tokens(agent->messages[i].tool_calls[k].arguments_json);
                }
            }
        }
    }
    for (size_t s = 0; s < agent->schema_count; s++) {
        total += 8; // schema envelope overhead
        if (agent->schemas[s].name) total += count_estimated_tokens(agent->schemas[s].name);
        if (agent->schemas[s].description) total += count_estimated_tokens(agent->schemas[s].description);
        if (agent->schemas[s].parameters_schema) {
            char *serialized = json_serialize(agent->schemas[s].parameters_schema);
            if (serialized) {
                total += count_estimated_tokens(serialized);
                free(serialized);
            }
        }
    }
    return total;
}

bool belya_agent_save_session(BelyaAgent *agent, const char *session_id, const char *title) {
    if (!agent || !agent->db || !session_id || strlen(session_id) == 0) return false;

    /* H5: batch the delete + all inserts in ONE transaction so a save does
       not write N WAL frames with N autocommits (the 1.3GB WAL root cause). */
    sqlite3_exec(agent->db, "BEGIN IMMEDIATE;", 0, 0, 0);

    // Upsert session metadata
    sqlite3_stmt *stmt;
    const char *sess_sql = "INSERT INTO sessions (id, title, model, updated_at) VALUES (?, ?, ?, CURRENT_TIMESTAMP) "
                           "ON CONFLICT(id) DO UPDATE SET title = excluded.title, model = excluded.model, updated_at = CURRENT_TIMESTAMP;";
    if (sqlite3_prepare_v2(agent->db, sess_sql, -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, session_id, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, title ? title : session_id, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 3, agent->gateway->model, -1, SQLITE_STATIC);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }

    // Delete existing session messages
    const char *del_sql = "DELETE FROM session_messages WHERE session_id = ?;";
    if (sqlite3_prepare_v2(agent->db, del_sql, -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, session_id, -1, SQLITE_STATIC);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }

    // Insert current messages
    const char *ins_sql = "INSERT INTO session_messages (session_id, idx, role, content, tool_call_id, tool_calls_json) VALUES (?, ?, ?, ?, ?, ?);";
    for (size_t i = 0; i < agent->msg_count; i++) {
        if (sqlite3_prepare_v2(agent->db, ins_sql, -1, &stmt, NULL) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, session_id, -1, SQLITE_STATIC);
            sqlite3_bind_int(stmt, 2, (int)i);
            sqlite3_bind_text(stmt, 3, agent->messages[i].role, -1, SQLITE_STATIC);
            sqlite3_bind_text(stmt, 4, agent->messages[i].content ? agent->messages[i].content : "", -1, SQLITE_STATIC);
            sqlite3_bind_text(stmt, 5, agent->messages[i].tool_call_id ? agent->messages[i].tool_call_id : "", -1, SQLITE_STATIC);

            char *tc_json = NULL;
            if (agent->messages[i].tool_calls && agent->messages[i].tool_call_count > 0) {
                JsonValue *arr = json_create_array();
                for (size_t k = 0; k < agent->messages[i].tool_call_count; k++) {
                    JsonValue *tc_obj = json_create_object();
                    json_obj_add(tc_obj, "id", json_create_string(agent->messages[i].tool_calls[k].id));
                    json_obj_add(tc_obj, "name", json_create_string(agent->messages[i].tool_calls[k].name));
                    json_obj_add(tc_obj, "arguments", json_create_string(agent->messages[i].tool_calls[k].arguments_json));
                    json_arr_add(arr, tc_obj);
                }
                tc_json = json_serialize(arr);
                json_free(arr);
            }

            sqlite3_bind_text(stmt, 6, tc_json ? tc_json : "", -1, SQLITE_STATIC);
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);
            if (tc_json) free(tc_json);
        }
    }

    sqlite3_exec(agent->db, "COMMIT;", 0, 0, 0);

    char save_summary[256];
    snprintf(save_summary, sizeof(save_summary), "Session '%s' saved (%zu messages)", session_id, agent->msg_count);
    belya_agent_log_timeline(agent, "session_saved", save_summary);

    almaz_agent_sync_self_model(agent);

    return true;
}

/* ---- session loading (shared by resume and --dump-prompt) ---- */

/* Convert one stored row into a BelyaMessage. 1 = ok, -1 = OOM/malformed. */
static int message_from_row(BelyaMessage *m, const char *role, const char *content,
                            const char *tool_call_id, const char *tool_calls_json) {
    memset(m, 0, sizeof(*m));
    m->role = xstrdup(role && *role ? role : "user");
    m->content = xstrdup(content ? content : "");
    if (!m->role || !m->content) return -1;
    if (tool_call_id && *tool_call_id) m->tool_call_id = xstrdup(tool_call_id);
    if (!tool_calls_json || !*tool_calls_json) return 1;

    JsonValue *arr = json_parse(tool_calls_json);
    if (!arr) return 1;
    if (arr->type == JSON_ARRAY && arr->u.array.count > 0) {
        m->tool_call_count = arr->u.array.count;
        m->tool_calls = calloc(m->tool_call_count, sizeof(ModelParsedToolCall));
        if (!m->tool_calls) {
            json_free(arr);
            return -1;
        }
        for (size_t k = 0; k < m->tool_call_count; k++) {
            JsonValue *tc = arr->u.array.items[k];
            const char *id = NULL, *name = NULL, *args = NULL;
            if (tc && tc->type == JSON_OBJECT) {
                id = json_obj_get_str(tc, "id");
                name = json_obj_get_str(tc, "name");
                args = json_obj_get_str(tc, "arguments");
            }
            m->tool_calls[k].id = xstrdup(id ? id : "");
            m->tool_calls[k].name = xstrdup(name ? name : "");
            m->tool_calls[k].arguments_json = xstrdup(args ? args : "{}");
        }
    }
    json_free(arr);
    return 1;
}

static void free_message_array(BelyaMessage *msgs, size_t count) {
    for (size_t i = 0; i < count; i++) free_single_message(&msgs[i]);
    free(msgs);
}

/* Install freshly loaded history, keeping the system prompt of THIS process:
   a resumed conversation must not resurrect the prompt it was created with, or
   a prompt fix never reaches an existing chat (dump mode relies on the same
   rule: it compares today's prompt against yesterday's transcript). */
static void swap_in_loaded_messages(BelyaAgent *agent, BelyaMessage *loaded, size_t count, size_t cap) {
    char *current_system = NULL;
    if (agent->msg_count > 0 && agent->messages[0].role &&
        strcmp(agent->messages[0].role, "system") == 0 &&
        agent->messages[0].content) {
        current_system = xstrdup(agent->messages[0].content);
    }

    for (size_t i = 0; i < agent->msg_count; i++) free_single_message(&agent->messages[i]);
    free(agent->messages);

    agent->messages = loaded;
    agent->msg_count = count;
    agent->msg_cap = cap;

    if (current_system) {
        if (agent->msg_count > 0 && agent->messages[0].role &&
            strcmp(agent->messages[0].role, "system") == 0) {
            free(agent->messages[0].content);
            agent->messages[0].content = current_system;
        } else {
            free(current_system);
        }
    }
}

/* Read rows through `sql` (column order: ord, role, content, tool_call_id,
   tool_calls_json) and install them. max_user_turns > 0 keeps the history
   through the Nth user row inclusive and drops everything after it. */
static bool load_session_rows(BelyaAgent *agent, sqlite3 *db, const char *sql,
                              const char *session_id, size_t max_user_turns) {
    if (!agent || !db || !session_id || !sql) return false;

    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, session_id, -1, SQLITE_STATIC);

    size_t count = 0;
    size_t cap = 32;
    size_t user_seen = 0;
    BelyaMessage *loaded = calloc(cap, sizeof(BelyaMessage));
    if (!loaded) { sqlite3_finalize(stmt); return false; }

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *role = (const char *)sqlite3_column_text(stmt, 1);
        if (max_user_turns > 0 && role && strcmp(role, "user") == 0) {
            if (user_seen >= max_user_turns) break;   /* past the requested turn */
            user_seen++;
        }
        if (count >= cap) {
            size_t ncap = cap * 2;
            BelyaMessage *more = realloc(loaded, sizeof(BelyaMessage) * ncap);
            if (!more) {
                free_message_array(loaded, count);
                sqlite3_finalize(stmt);
                return false;
            }
            loaded = more;
            cap = ncap;
        }
        if (message_from_row(&loaded[count],
                             role,
                             (const char *)sqlite3_column_text(stmt, 2),
                             (const char *)sqlite3_column_text(stmt, 3),
                             (const char *)sqlite3_column_text(stmt, 4)) != 1) {
            free_message_array(loaded, count + 1);
            sqlite3_finalize(stmt);
            return false;
        }
        count++;
        /* The prompt for turn N ends on its user message: stop there. */
        if (max_user_turns > 0 && role && strcmp(role, "user") == 0 &&
            user_seen >= max_user_turns) break;
    }
    sqlite3_finalize(stmt);

    if (count == 0) {
        free(loaded);
        return false;
    }

    swap_in_loaded_messages(agent, loaded, count, cap);
    return true;
}

bool belya_agent_load_session_db(BelyaAgent *agent, sqlite3 *db, const char *session_id,
                                 size_t max_user_turns) {
    static const char *sql_live =
        "SELECT idx, role, content, tool_call_id, tool_calls_json FROM session_messages "
        "WHERE session_id = ? ORDER BY idx ASC;";
    if (load_session_rows(agent, db, sql_live, session_id, max_user_turns)) return true;

    /* Compaction moves turns here; a replay corpus has to see them. */
    static const char *sql_archived =
        "SELECT turn_idx, role, content, NULL, tool_calls_json FROM session_messages_archived "
        "WHERE session_id = ? ORDER BY turn_idx ASC, id ASC;";
    return load_session_rows(agent, db, sql_archived, session_id, max_user_turns);
}

bool belya_agent_load_session(BelyaAgent *agent, const char *session_id) {
    if (!agent || !agent->db || !session_id) return false;
    if (!belya_agent_load_session_db(agent, agent->db, session_id, 0)) return false;

    if (!agent->prompt_dump_mode) {
        char load_summary[256];
        snprintf(load_summary, sizeof(load_summary), "Session '%s' restored (%zu messages)",
                 session_id, agent->msg_count);
        belya_agent_log_timeline(agent, "session_loaded", load_summary);
    }
    return true;
}

bool belya_agent_load_messages_json(BelyaAgent *agent, const char *path, size_t max_user_turns) {
    if (!agent || !path) return false;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
    long sz = ftell(f);
    if (sz <= 0 || sz > (64 * 1024 * 1024)) { fclose(f); return false; }
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return false; }
    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return false; }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[rd] = '\0';

    JsonValue *root = json_parse(buf);
    free(buf);
    if (!root || root->type != JSON_ARRAY || root->u.array.count == 0) {
        if (root) json_free(root);
        return false;
    }

    size_t count = 0, cap = root->u.array.count + 1;
    size_t user_seen = 0;
    BelyaMessage *loaded = calloc(cap, sizeof(BelyaMessage));
    if (!loaded) { json_free(root); return false; }

    for (size_t i = 0; i < root->u.array.count; i++) {
        JsonValue *row = root->u.array.items[i];
        if (!row || row->type != JSON_OBJECT) continue;
        const char *role = json_obj_get_str(row, "role");
        if (max_user_turns > 0 && role && strcmp(role, "user") == 0) {
            if (user_seen >= max_user_turns) break;
            user_seen++;
        }
        const char *content = json_obj_get_str(row, "content");
        const char *tool_call_id = json_obj_get_str(row, "tool_call_id");
        JsonValue *tcs = json_obj_get(row, "tool_calls");
        char *tcs_json = (tcs && tcs->type == JSON_ARRAY) ? json_serialize(tcs) : NULL;
        if (message_from_row(&loaded[count], role, content, tool_call_id, tcs_json) != 1) {
            free(tcs_json);
            free_message_array(loaded, count + 1);
            json_free(root);
            return false;
        }
        free(tcs_json);
        count++;
        if (max_user_turns > 0 && role && strcmp(role, "user") == 0 &&
            user_seen >= max_user_turns) break;
    }
    json_free(root);

    if (count == 0) { free(loaded); return false; }
    swap_in_loaded_messages(agent, loaded, count, cap);
    return true;
}

int belya_agent_session_channel(sqlite3 *db, const char *session_id) {
    if (!db || !session_id) return -1;
    static const char *sqls[2] = {
        "SELECT content FROM session_messages WHERE session_id = ? AND role = 'system' ORDER BY idx ASC LIMIT 1;",
        "SELECT content FROM session_messages_archived WHERE session_id = ? AND role = 'system' ORDER BY turn_idx ASC, id ASC LIMIT 1;"
    };
    for (int s = 0; s < 2; s++) {
        sqlite3_stmt *stmt = NULL;
        if (sqlite3_prepare_v2(db, sqls[s], -1, &stmt, NULL) != SQLITE_OK) continue;
        sqlite3_bind_text(stmt, 1, session_id, -1, SQLITE_STATIC);
        int verdict = -1;
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const char *content = (const char *)sqlite3_column_text(stmt, 0);
            verdict = (content && strstr(content, "Channel Contract (Telegram)") != NULL) ? 1 : 0;
        }
        sqlite3_finalize(stmt);
        if (verdict >= 0) return verdict;
    }
    return -1;
}

char *belya_agent_list_sessions(BelyaAgent *agent) {
    if (!agent || !agent->db) return xstrdup("Session store not active.");

    sqlite3_stmt *stmt;
    const char *sql = "SELECT s.id, s.title, s.model, s.updated_at, COUNT(m.id) "
                      "FROM sessions s LEFT JOIN session_messages m ON s.id = m.session_id "
                      "GROUP BY s.id ORDER BY s.updated_at DESC LIMIT 15;";
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        return xstrdup("Failed to query sessions table.");
    }

    DynString ds = dyn_str_new();
    dyn_str_append(&ds, "=== Saved Sessions ===\n");
    size_t count = 0;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *id = (const char *)sqlite3_column_text(stmt, 0);
        const char *title = (const char *)sqlite3_column_text(stmt, 1);
        const char *model = (const char *)sqlite3_column_text(stmt, 2);
        const char *updated = (const char *)sqlite3_column_text(stmt, 3);
        int msgs = sqlite3_column_int(stmt, 4);

        dyn_str_appendf(&ds, "• [%s] \"%s\" (%d msgs) | Model: %s | Saved: %s\n",
            id ? id : "", title ? title : "", msgs, model ? model : "", updated ? updated : "");
        count++;
    }
    sqlite3_finalize(stmt);

    if (count == 0) dyn_str_append(&ds, "No saved sessions found. Use /save <session_id> to checkpoint.");
    return ds.data;
}

char *belya_agent_reflect_and_distill(BelyaAgent *agent) {
    if (!agent || agent->msg_count <= 2) {
        return xstrdup("Not enough conversation turns to distill a reusable skill.");
    }

    DynString skill = dyn_str_new();
    dyn_str_append(&skill, "Distilled Workflow Trajectory:\n");
    int tool_uses = 0;

    for (size_t i = 1; i < agent->msg_count; i++) {
        if (agent->messages[i].tool_calls && agent->messages[i].tool_call_count > 0) {
            for (size_t k = 0; k < agent->messages[i].tool_call_count; k++) {
                dyn_str_appendf(&skill, "Step: Tool %s with arguments: %s\n",
                    agent->messages[i].tool_calls[k].name,
                    agent->messages[i].tool_calls[k].arguments_json);
                tool_uses++;
            }
        }
    }

    if (tool_uses == 0) {
        dyn_str_free(&skill);
        return xstrdup("No tool actions detected in recent turns to distill.");
    }

    char topic[128];
    snprintf(topic, sizeof(topic), "Skill (%s)", agent->messages[1].content ? agent->messages[1].content : "workflow");
    if (strlen(topic) > 60) {
        topic[57] = '.'; topic[58] = '.'; topic[59] = '.'; topic[60] = '\0';
    }

    // Auto-generate clean slug name for disk persistence into skills/<slug>/SKILL.md
    char slug[64] = "auto_";
    size_t s_idx = 5;
    const char *raw_prompt = (agent->messages[1].content) ? agent->messages[1].content : "workflow";
    for (size_t p = 0; raw_prompt[p] && s_idx < sizeof(slug) - 1; p++) {
        char ch = raw_prompt[p];
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) {
            slug[s_idx++] = (ch >= 'A' && ch <= 'Z') ? (char)(ch + 32) : ch;
        } else if (s_idx > 5 && slug[s_idx - 1] != '_') {
            slug[s_idx++] = '_';
        }
    }
    while (s_idx > 5 && slug[s_idx - 1] == '_') s_idx--;
    slug[s_idx] = '\0';
    if (s_idx <= 5) {
        snprintf(slug, sizeof(slug), "auto_skill_%ld", (long)time(NULL));
    }

    // Closed-Loop Evolution: Save and mirror to skills/<slug>/SKILL.md (for persistent DBs)
    belya_agent_save_skill(agent, slug, raw_prompt, topic, skill.data);

    belya_agent_persist_memory(agent, topic, skill.data);
    dyn_str_free(&skill);

    belya_agent_log_timeline(agent, "skill_distilled", topic);

    DynString res = dyn_str_new();
    dyn_str_appendf(&res, "Successfully distilled and indexed skill into SQLite FTS5 memory under topic: '%s'", topic);
    return res.data;
}

bool belya_agent_save_skill(BelyaAgent *agent, const char *name, const char *trigger, const char *desc, const char *instructions) {
    if (!agent || !agent->db || !name || !instructions) return false;
    const char *trig = (trigger && strlen(trigger) > 0) ? trigger : name;
    const char *description = (desc && strlen(desc) > 0) ? desc : name;

    DynString content = dyn_str_new();
    dyn_str_appendf(&content, "Description: %s\nInstructions:\n%s", description, instructions);

    bool persisted = belya_agent_persist_memory_scoped(agent, name, content.data, "skills", trig);
    dyn_str_free(&content);

    // File-first disk mirroring: persist to skills/<name>/SKILL.md (only for persistent databases)
    if (agent->db_path[0] && strncmp(agent->db_path, "test_", 5) != 0 && strcmp(agent->db_path, ":memory:") != 0) {
        char skill_dir[256];
        snprintf(skill_dir, sizeof(skill_dir), "skills/%s", name);
        mkdir("skills", 0755);
        mkdir(skill_dir, 0755);
        char skill_file[512];
        snprintf(skill_file, sizeof(skill_file), "skills/%s/SKILL.md", name);
        if (access(skill_file, F_OK) != 0) {
            FILE *sf = fopen(skill_file, "w");
            if (sf) {
                fprintf(sf, "---\nname: %s\ndescription: %s\ntriggers: [%s]\n---\n\n%s\n",
                        name, description, trig, instructions);
                fclose(sf);
            }
        }
    }

    char summary[256];
    snprintf(summary, sizeof(summary), "Skill saved: %s (Trigger: %s)", name, trig);
    if (persisted) {
        belya_agent_log_timeline(agent, "skill_saved", summary);
    }
    return persisted;
}

size_t belya_agent_load_disk_skills(BelyaAgent *agent, const char *skills_dir) {
    if (!agent || !agent->db) return 0;
    const char *dir_path = (skills_dir && strlen(skills_dir) > 0) ? skills_dir : "skills";
    DIR *d = opendir(dir_path);
    if (!d) return 0;

    struct dirent *entry;
    size_t loaded = 0;

    while ((entry = readdir(d)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;

        char skill_md_path[512];
        struct stat st;

        snprintf(skill_md_path, sizeof(skill_md_path), "%s/%s/SKILL.md", dir_path, entry->d_name);
        if (stat(skill_md_path, &st) != 0) {
            snprintf(skill_md_path, sizeof(skill_md_path), "%s/%s", dir_path, entry->d_name);
            if (stat(skill_md_path, &st) != 0 || !strstr(entry->d_name, ".md")) {
                continue;
            }
        }

        FILE *f = fopen(skill_md_path, "r");
        if (!f) continue;
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (sz <= 0 || sz > 500000) {
            fclose(f);
            continue;
        }

        char *buf = malloc((size_t)sz + 1);
        if (!buf) {
            fclose(f);
            continue;
        }
        size_t nread = fread(buf, 1, (size_t)sz, f);
        buf[nread] = '\0';
        fclose(f);

        Frontmatter *fm = frontmatter_parse(buf);
        if (fm) {
            const char *name = frontmatter_get_scalar(fm, "name");
            if (!name) name = entry->d_name;

            const char *desc = frontmatter_get_scalar(fm, "description");
            if (!desc) desc = name;

            char *trigs = frontmatter_get_list_as_string(fm, "triggers", ", ");
            const char *trig_str = trigs ? trigs : frontmatter_get_scalar(fm, "triggers");
            if (!trig_str) trig_str = name;

            const char *instructions = fm->body ? fm->body : buf;

            if (belya_agent_save_skill(agent, name, trig_str, desc, instructions)) {
                loaded++;
            }

            if (trigs) free(trigs);
            frontmatter_free(fm);
        } else {
            if (belya_agent_save_skill(agent, entry->d_name, entry->d_name, entry->d_name, buf)) {
                loaded++;
            }
        }
        free(buf);
    }
    closedir(d);
    return loaded;
}

size_t belya_agent_load_rule_packs(BelyaAgent *agent, const char *rules_dir, DynString *out_rules) {
    (void)agent;
    if (!out_rules) return 0;
    const char *dir_path = (rules_dir && strlen(rules_dir) > 0) ? rules_dir : "rules";
    DIR *d = opendir(dir_path);
    if (!d) return 0;

    struct dirent *cat_entry;
    size_t loaded = 0;

    bool has_c = (access("Makefile", F_OK) == 0 || access("CMakeLists.txt", F_OK) == 0 ||
                  access("main.c", F_OK) == 0 || access("belya_agent.c", F_OK) == 0);
    bool has_python = (access("requirements.txt", F_OK) == 0 || access("setup.py", F_OK) == 0 ||
                       access("pyproject.toml", F_OK) == 0);
    bool has_git = (access(".git", F_OK) == 0);

    while ((cat_entry = readdir(d)) != NULL) {
        if (strcmp(cat_entry->d_name, ".") == 0 || strcmp(cat_entry->d_name, "..") == 0) continue;

        char cat_path[512];
        snprintf(cat_path, sizeof(cat_path), "%s/%s", dir_path, cat_entry->d_name);

        struct stat st;
        if (stat(cat_path, &st) != 0 || !S_ISDIR(st.st_mode)) continue;

        const char *category = cat_entry->d_name;

        bool active = false;
        if (strcmp(category, "common") == 0 || strcmp(category, "general") == 0) active = true;
        else if (strcmp(category, "c") == 0 && has_c) active = true;
        else if (strcmp(category, "python") == 0 && has_python) active = true;
        else if (strcmp(category, "security") == 0) active = true;
        else if (strcmp(category, "git") == 0 && has_git) active = true;

        if (!active) continue;

        DIR *sub = opendir(cat_path);
        if (!sub) continue;

        struct dirent *rule_file;
        while ((rule_file = readdir(sub)) != NULL) {
            if (rule_file->d_name[0] == '.') continue;
            if (!strstr(rule_file->d_name, ".md")) continue;

            char full_rule_path[1024];
            snprintf(full_rule_path, sizeof(full_rule_path), "%s/%s", cat_path, rule_file->d_name);

            FILE *rf = fopen(full_rule_path, "r");
            if (!rf) continue;

            fseek(rf, 0, SEEK_END);
            long rsz = ftell(rf);
            fseek(rf, 0, SEEK_SET);

            if (rsz <= 0 || rsz > 200000) {
                fclose(rf);
                continue;
            }

            char *rbuf = malloc((size_t)rsz + 1);
            if (!rbuf) {
                fclose(rf);
                continue;
            }
            size_t rread = fread(rbuf, 1, (size_t)rsz, rf);
            rbuf[rread] = '\0';
            fclose(rf);

            Frontmatter *rfm = frontmatter_parse(rbuf);
            const char *rule_body = (rfm && rfm->body) ? rfm->body : rbuf;

            dyn_str_appendf(out_rules, "\n\n=== Composable Rule Pack: %s/%s ===\n%s",
                            category, rule_file->d_name, rule_body);
            loaded++;

            if (rfm) frontmatter_free(rfm);
            free(rbuf);
        }
        closedir(sub);
    }
    closedir(d);
    return loaded;
}

char *belya_agent_search_skills(BelyaAgent *agent, const char *query) {
    if (!agent || !agent->db) return xstrdup("Memory database not active.");
    DynString ds = dyn_str_new();
    sqlite3_stmt *stmt;
    const char *sql = "SELECT topic, room, content, salience, access_count FROM agent_memory "
                      "WHERE wing = 'skills' AND (topic LIKE ? OR room LIKE ? OR content LIKE ?) "
                      "ORDER BY salience DESC LIMIT 10;";
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) == SQLITE_OK) {
        char pat[256];
        snprintf(pat, sizeof(pat), "%%%s%%", query ? query : "");
        sqlite3_bind_text(stmt, 1, pat, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, pat, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 3, pat, -1, SQLITE_STATIC);

        dyn_str_append(&ds, "=== Reusable Agent Skills ===\n");
        size_t count = 0;
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const char *name = (const char *)sqlite3_column_text(stmt, 0);
            const char *trig = (const char *)sqlite3_column_text(stmt, 1);
            const char *content = (const char *)sqlite3_column_text(stmt, 2);
            double sal = sqlite3_column_double(stmt, 3);
            int hits = sqlite3_column_int(stmt, 4);

            dyn_str_appendf(&ds, "\n### Skill: %s [Trigger: %s | Salience: %.1f | Uses: %d]\n%s\n",
                name ? name : "", trig ? trig : "", sal, hits, content ? content : "");
            count++;
        }
        sqlite3_finalize(stmt);
        if (count == 0) dyn_str_append(&ds, "No matching skills found in procedural memory.");
    }
    return ds.data;
}

char *belya_agent_get_skills_manifest(BelyaAgent *agent) {
    if (!agent || !agent->db) return NULL;
    sqlite3_stmt *stmt;
    const char *sql = "SELECT topic, room, content FROM agent_memory WHERE wing = 'skills' ORDER BY salience DESC, access_count DESC LIMIT 20;";
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) return NULL;

    DynString ds = dyn_str_new();
    size_t count = 0;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *name = (const char *)sqlite3_column_text(stmt, 0);
        const char *trig = (const char *)sqlite3_column_text(stmt, 1);
        const char *content = (const char *)sqlite3_column_text(stmt, 2);

        char short_desc[128] = "Reusable procedural skill";
        if (content) {
            const char *d_start = strstr(content, "Description: ");
            if (d_start) {
                d_start += strlen("Description: ");
                const char *nl = strchr(d_start, '\n');
                size_t dlen = nl ? (size_t)(nl - d_start) : strlen(d_start);
                if (dlen > sizeof(short_desc) - 1) dlen = sizeof(short_desc) - 1;
                memcpy(short_desc, d_start, dlen);
                short_desc[dlen] = '\0';
            }
        }
        dyn_str_appendf(&ds, "- %s (Trigger: %s): %s\n", name ? name : "", trig ? trig : "", short_desc);
        count++;
    }
    sqlite3_finalize(stmt);
    if (count == 0) {
        dyn_str_free(&ds);
        return NULL;
    }
    return ds.data;
}

char *belya_agent_match_skill_for_prompt(BelyaAgent *agent, const char *user_prompt) {
    if (!agent || !agent->db || !user_prompt || strlen(user_prompt) == 0) return NULL;
    sqlite3_stmt *stmt;
    const char *sql = "SELECT id, topic, room, content FROM agent_memory WHERE wing = 'skills' ORDER BY salience DESC;";
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) return NULL;

    char *matched_content = NULL;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        int mid = sqlite3_column_int(stmt, 0);
        const char *name = (const char *)sqlite3_column_text(stmt, 1);
        const char *trig = (const char *)sqlite3_column_text(stmt, 2);
        const char *content = (const char *)sqlite3_column_text(stmt, 3);

        bool matches = false;
        if (trig && strlen(trig) > 0) {
            char *trig_copy = xstrdup(trig);
            if (trig_copy) {
                char *token_ctx = NULL;
                char *tok = strtok_r(trig_copy, ",;", &token_ctx);
                while (tok) {
                    while (*tok == ' ' || *tok == '\t') tok++;
                    char *tend = tok + strlen(tok) - 1;
                    while (tend >= tok && isspace((unsigned char)*tend)) {
                        *tend = '\0';
                        tend--;
                    }
                    if (strlen(tok) > 0 && contains_case_insensitive(user_prompt, tok)) {
                        matches = true;
                        break;
                    }
                    tok = strtok_r(NULL, ",;", &token_ctx);
                }
                free(trig_copy);
            }
        }
        if (!matches && name && strlen(name) > 0 && contains_case_insensitive(user_prompt, name)) {
            matches = true;
        }

        if (matches && content) {
            matched_content = xstrdup(content);
            // Boost salience and access count
            sqlite3_stmt *up_stmt;
            const char *up_sql = "UPDATE agent_memory SET access_count = access_count + 1, "
                                 "salience = MIN(salience + 0.2, 5.0), last_accessed_at = CURRENT_TIMESTAMP WHERE id = ?;";
            if (sqlite3_prepare_v2(agent->db, up_sql, -1, &up_stmt, NULL) == SQLITE_OK) {
                sqlite3_bind_int(up_stmt, 1, mid);
                sqlite3_step(up_stmt);
                sqlite3_finalize(up_stmt);
            }
            break;
        }
    }
    sqlite3_finalize(stmt);
    return matched_content;
}

// ==================== Belya Agency Declarative Manifests & Dynamic Routing ====================

bool belya_agent_save_manifest(BelyaAgent *agent, const char *name, const char *role, const char *tools, const char *model, int max_turns, const char *instructions) {
    if (!agent || !agent->db || !name || !role || !tools || !instructions) return false;

    const char *mdl = (model && strlen(model) > 0) ? model : "inherit";
    int turns = max_turns > 0 ? max_turns : 5;

    sqlite3_stmt *stmt = NULL;
    const char *sql = "INSERT INTO agent_manifests (name, role, tools, model, max_turns, instructions) "
                      "VALUES (?, ?, ?, ?, ?, ?) "
                      "ON CONFLICT(name) DO UPDATE SET "
                      "role=excluded.role, tools=excluded.tools, model=excluded.model, "
                      "max_turns=excluded.max_turns, instructions=excluded.instructions, created_at=CURRENT_TIMESTAMP;";
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) return false;

    sqlite3_bind_text(stmt, 1, name, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 2, role, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 3, tools, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 4, mdl, -1, SQLITE_STATIC);
    sqlite3_bind_int(stmt, 5, turns);
    sqlite3_bind_text(stmt, 6, instructions, -1, SQLITE_STATIC);

    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE) return false;

    // Ingest into FTS5 index if active
    if (agent->has_fts5) {
        const char *del_fts = "DELETE FROM agent_manifests_fts WHERE name = ?;";
        if (sqlite3_prepare_v2(agent->db, del_fts, -1, &stmt, NULL) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, name, -1, SQLITE_STATIC);
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);
        }

        const char *ins_fts = "INSERT INTO agent_manifests_fts (name, role, instructions, tools) VALUES (?, ?, ?, ?);";
        if (sqlite3_prepare_v2(agent->db, ins_fts, -1, &stmt, NULL) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, name, -1, SQLITE_STATIC);
            sqlite3_bind_text(stmt, 2, role, -1, SQLITE_STATIC);
            sqlite3_bind_text(stmt, 3, instructions, -1, SQLITE_STATIC);
            sqlite3_bind_text(stmt, 4, tools, -1, SQLITE_STATIC);
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);
        }
    }
    return true;
}

size_t belya_agent_load_manifests(BelyaAgent *agent, const char *agents_dir) {
    if (!agent || !agent->db) return 0;
    const char *dir_path = (agents_dir && strlen(agents_dir) > 0) ? agents_dir : "agents";
    DIR *d = opendir(dir_path);
    if (!d) return 0;

    struct dirent *entry;
    size_t loaded = 0;

    while ((entry = readdir(d)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        const char *dot = strrchr(entry->d_name, '.');
        if (!dot || strcmp(dot, ".md") != 0) continue;

        char path[512];
        snprintf(path, sizeof(path), "%s/%s", dir_path, entry->d_name);

        FILE *f = fopen(path, "r");
        if (!f) continue;
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (sz <= 0 || sz > 500000) {
            fclose(f);
            continue;
        }

        char *buf = malloc((size_t)sz + 1);
        if (!buf) {
            fclose(f);
            continue;
        }
        size_t nread = fread(buf, 1, (size_t)sz, f);
        buf[nread] = '\0';
        fclose(f);

        Frontmatter *fm = frontmatter_parse(buf);
        if (fm) {
            const char *name = frontmatter_get_scalar(fm, "name");
            char temp_name[256];
            if (!name) {
                snprintf(temp_name, sizeof(temp_name), "%s", entry->d_name);
                char *dot_in_name = strrchr(temp_name, '.');
                if (dot_in_name) *dot_in_name = '\0';
                name = temp_name;
            }

            const char *role = frontmatter_get_scalar(fm, "role");
            if (!role) role = name;

            char *tools_list_str = frontmatter_get_list_as_string(fm, "tools", ",");
            const char *tools_str = tools_list_str ? tools_list_str : frontmatter_get_scalar(fm, "tools");
            if (!tools_str) tools_str = "read_file";

            const char *model = frontmatter_get_scalar(fm, "model");
            if (!model) model = "inherit";

            const char *turns_str = frontmatter_get_scalar(fm, "max_turns");
            int max_turns = (turns_str && atoi(turns_str) > 0) ? atoi(turns_str) : 5;

            const char *instructions = fm->body ? fm->body : "";

            if (belya_agent_save_manifest(agent, name, role, tools_str, model, max_turns, instructions)) {
                loaded++;
            }

            if (tools_list_str) free(tools_list_str);
            frontmatter_free(fm);
        }
        free(buf);
    }
    closedir(d);
    if (agent->has_fts5) {
        sqlite3_exec(agent->db, "INSERT INTO agent_manifests_fts(agent_manifests_fts) VALUES('rebuild');", NULL, NULL, NULL);
    }
    return loaded;
}

BelyaAgentManifest *belya_agent_get_manifest(BelyaAgent *agent, const char *name) {
    if (!agent || !agent->db || !name) return NULL;
    sqlite3_stmt *stmt = NULL;
    const char *sql = "SELECT name, role, tools, model, max_turns, instructions FROM agent_manifests WHERE name = ? LIMIT 1;";
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) return NULL;
    sqlite3_bind_text(stmt, 1, name, -1, SQLITE_STATIC);

    if (sqlite3_step(stmt) != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        return NULL;
    }

    BelyaAgentManifest *m = calloc(1, sizeof(BelyaAgentManifest));
    if (!m) {
        sqlite3_finalize(stmt);
        return NULL;
    }

    const char *c_name = (const char *)sqlite3_column_text(stmt, 0);
    const char *c_role = (const char *)sqlite3_column_text(stmt, 1);
    const char *c_tools = (const char *)sqlite3_column_text(stmt, 2);
    const char *c_model = (const char *)sqlite3_column_text(stmt, 3);
    int c_turns = sqlite3_column_int(stmt, 4);
    const char *c_inst = (const char *)sqlite3_column_text(stmt, 5);

    m->name = xstrdup(c_name ? c_name : "");
    m->role = xstrdup(c_role ? c_role : "");
    m->tools = xstrdup(c_tools ? c_tools : "");
    m->model = xstrdup(c_model ? c_model : "inherit");
    m->max_turns = c_turns > 0 ? c_turns : 5;
    m->instructions = xstrdup(c_inst ? c_inst : "");

    if (!m->name || !m->role || !m->tools || !m->model || !m->instructions) {
        belya_agent_manifest_free(m);
        sqlite3_finalize(stmt);
        return NULL;
    }

    sqlite3_finalize(stmt);
    return m;
}

BelyaAgentManifest *belya_agent_route_manifest(BelyaAgent *agent, const char *query) {
    if (!agent || !agent->db || !query || strlen(query) == 0) return NULL;

    // 1. Direct name lookup
    BelyaAgentManifest *direct = belya_agent_get_manifest(agent, query);
    if (direct) return direct;

    // 2. FTS5 ranked dynamic routing
    if (agent->has_fts5) {
        sqlite3_stmt *stmt = NULL;
        const char *fts_sql = "SELECT name FROM agent_manifests_fts WHERE agent_manifests_fts MATCH ? ORDER BY rank LIMIT 1;";
        if (sqlite3_prepare_v2(agent->db, fts_sql, -1, &stmt, NULL) == SQLITE_OK) {
            DynString clean_q = dyn_str_new();
            for (const char *p = query; *p; p++) {
                if (isalnum((unsigned char)*p) || *p == ' ') dyn_str_append_len(&clean_q, p, 1);
            }
            if (clean_q.len > 0) {
                sqlite3_bind_text(stmt, 1, clean_q.data, -1, SQLITE_STATIC);
                if (sqlite3_step(stmt) == SQLITE_ROW) {
                    const char *matched_name = (const char *)sqlite3_column_text(stmt, 0);
                    if (matched_name) {
                        BelyaAgentManifest *m = belya_agent_get_manifest(agent, matched_name);
                        sqlite3_finalize(stmt);
                        dyn_str_free(&clean_q);
                        return m;
                    }
                }
            }
            dyn_str_free(&clean_q);
            sqlite3_finalize(stmt);
        }
    }

    // 3. Fallback: Substring match across name, role, and instructions
    sqlite3_stmt *stmt = NULL;
    const char *like_sql = "SELECT name FROM agent_manifests WHERE ? LIKE '%' || name || '%' OR role LIKE '%' || ? || '%' LIMIT 1;";
    if (sqlite3_prepare_v2(agent->db, like_sql, -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, query, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, query, -1, SQLITE_STATIC);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const char *matched_name = (const char *)sqlite3_column_text(stmt, 0);
            if (matched_name) {
                BelyaAgentManifest *m = belya_agent_get_manifest(agent, matched_name);
                sqlite3_finalize(stmt);
                return m;
            }
        }
        sqlite3_finalize(stmt);
    }

    return NULL;
}

void belya_agent_manifest_free(BelyaAgentManifest *m) {
    if (!m) return;
    if (m->name) free(m->name);
    if (m->role) free(m->role);
    if (m->tools) free(m->tools);
    if (m->model) free(m->model);
    if (m->instructions) free(m->instructions);
    free(m);
}

char *belya_agent_list_manifests(BelyaAgent *agent) {
    if (!agent || !agent->db) return NULL;
    sqlite3_stmt *stmt = NULL;
    const char *sql = "SELECT name, role, tools, max_turns FROM agent_manifests ORDER BY name ASC;";
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) return NULL;

    DynString ds = dyn_str_new();
    dyn_str_append(&ds, "Registered Belya Agency Subagents:\n");
    int count = 0;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        count++;
        const char *name = (const char *)sqlite3_column_text(stmt, 0);
        const char *role = (const char *)sqlite3_column_text(stmt, 1);
        const char *tools = (const char *)sqlite3_column_text(stmt, 2);
        int turns = sqlite3_column_int(stmt, 3);
        dyn_str_appendf(&ds, "  • [%s] %s (Turns: %d, Tools: %s)\n", name ? name : "", role ? role : "", turns, tools ? tools : "");
    }
    sqlite3_finalize(stmt);

    if (count == 0) {
        dyn_str_append(&ds, "  (No agent manifests registered)\n");
    }
    return ds.data;
}

// ==================== End Belya Agency Declarative Manifests ====================

// ==================== Phase 3: Relational Task Board, Cron Engine & Dream Sweep ====================

int64_t belya_agent_task_create(BelyaAgent *agent, const char *subject, const char *description, const char *dependencies, const char *assigned_agent) {
    if (!agent || !agent->db || !subject || strlen(subject) == 0) return -1;
    const char *sql = "INSERT INTO agent_tasks (subject, description, status, dependencies, assigned_agent, updated_at) "
                      "VALUES (?, ?, 'pending', ?, ?, CURRENT_TIMESTAMP);";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_text(stmt, 1, subject, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 2, description ? description : "", -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 3, dependencies ? dependencies : "", -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 4, assigned_agent ? assigned_agent : "Almaz", -1, SQLITE_STATIC);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) return -1;
    int64_t tid = (int64_t)sqlite3_last_insert_rowid(agent->db);
    belya_agent_log_timeline(agent, "task_created", subject);
    return tid;
}

bool belya_agent_task_update(BelyaAgent *agent, int64_t task_id, const char *status, const char *description) {
    if (!agent || !agent->db || task_id <= 0) return false;
    if (status) {
        if (strcmp(status, "pending") != 0 && strcmp(status, "in_progress") != 0 &&
            strcmp(status, "completed") != 0 && strcmp(status, "failed") != 0 &&
            strcmp(status, "blocked") != 0) {
            return false;
        }
    }
    sqlite3_stmt *stmt = NULL;
    if (description && status) {
        const char *sql = "UPDATE agent_tasks SET status = ?, description = ?, updated_at = CURRENT_TIMESTAMP WHERE id = ?;";
        if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) return false;
        sqlite3_bind_text(stmt, 1, status, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, description, -1, SQLITE_STATIC);
        sqlite3_bind_int64(stmt, 3, task_id);
    } else if (status) {
        const char *sql = "UPDATE agent_tasks SET status = ?, updated_at = CURRENT_TIMESTAMP WHERE id = ?;";
        if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) return false;
        sqlite3_bind_text(stmt, 1, status, -1, SQLITE_STATIC);
        sqlite3_bind_int64(stmt, 2, task_id);
    } else if (description) {
        const char *sql = "UPDATE agent_tasks SET description = ?, updated_at = CURRENT_TIMESTAMP WHERE id = ?;";
        if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) return false;
        sqlite3_bind_text(stmt, 1, description, -1, SQLITE_STATIC);
        sqlite3_bind_int64(stmt, 2, task_id);
    } else {
        return false;
    }
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc == SQLITE_DONE) {
        char sum[128];
        snprintf(sum, sizeof(sum), "Task #%lld updated: status=%s", (long long)task_id, status ? status : "same");
        belya_agent_log_timeline(agent, "task_updated", sum);
        return true;
    }
    return false;
}

char *belya_agent_task_list(BelyaAgent *agent, const char *status_filter) {
    if (!agent || !agent->db) return xstrdup("Task database not initialized.");
    DynString ds = dyn_str_new();
    sqlite3_stmt *stmt = NULL;
    bool filter = (status_filter && strlen(status_filter) > 0 && strcmp(status_filter, "all") != 0);
    const char *sql = filter ?
        "SELECT id, subject, status, assigned_agent, dependencies FROM agent_tasks WHERE status = ? ORDER BY id ASC;" :
        "SELECT id, subject, status, assigned_agent, dependencies FROM agent_tasks ORDER BY id ASC;";
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        return xstrdup("Failed to query tasks.");
    }
    if (filter) {
        sqlite3_bind_text(stmt, 1, status_filter, -1, SQLITE_STATIC);
    }
    dyn_str_append(&ds, "=== Active Task Board ===\n");
    int count = 0;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        count++;
        int64_t tid = sqlite3_column_int64(stmt, 0);
        const char *subj = (const char *)sqlite3_column_text(stmt, 1);
        const char *st = (const char *)sqlite3_column_text(stmt, 2);
        const char *asgn = (const char *)sqlite3_column_text(stmt, 3);
        const char *deps = (const char *)sqlite3_column_text(stmt, 4);
        dyn_str_appendf(&ds, "[#%lld] [%s] %s | Assigned: %s | Deps: %s\n",
            (long long)tid, st ? st : "pending", subj ? subj : "", asgn ? asgn : "unassigned",
            (deps && strlen(deps) > 0) ? deps : "none");
    }
    sqlite3_finalize(stmt);
    if (count == 0) {
        dyn_str_append(&ds, "No tasks found.\n");
    }
    return ds.data;
}

char *belya_agent_task_get(BelyaAgent *agent, int64_t task_id) {
    if (!agent || !agent->db || task_id <= 0) return xstrdup("Invalid task ID.");
    const char *sql = "SELECT id, subject, description, status, dependencies, assigned_agent, created_at, updated_at "
                      "FROM agent_tasks WHERE id = ?;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) return xstrdup("Database query failed.");
    sqlite3_bind_int64(stmt, 1, task_id);
    if (sqlite3_step(stmt) != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        return xstrdup("Task not found.");
    }
    DynString ds = dyn_str_new();
    dyn_str_appendf(&ds, "Task #%lld:\n", (long long)sqlite3_column_int64(stmt, 0));
    dyn_str_appendf(&ds, "  Subject:      %s\n", sqlite3_column_text(stmt, 1) ? (const char *)sqlite3_column_text(stmt, 1) : "");
    dyn_str_appendf(&ds, "  Status:       %s\n", sqlite3_column_text(stmt, 3) ? (const char *)sqlite3_column_text(stmt, 3) : "pending");
    dyn_str_appendf(&ds, "  Assigned:     %s\n", sqlite3_column_text(stmt, 5) ? (const char *)sqlite3_column_text(stmt, 5) : "unassigned");
    dyn_str_appendf(&ds, "  Dependencies: %s\n", sqlite3_column_text(stmt, 4) ? (const char *)sqlite3_column_text(stmt, 4) : "none");
    dyn_str_appendf(&ds, "  Created At:   %s\n", sqlite3_column_text(stmt, 6) ? (const char *)sqlite3_column_text(stmt, 6) : "");
    dyn_str_appendf(&ds, "  Updated At:   %s\n", sqlite3_column_text(stmt, 7) ? (const char *)sqlite3_column_text(stmt, 7) : "");
    dyn_str_appendf(&ds, "  Description:  %s\n", sqlite3_column_text(stmt, 2) ? (const char *)sqlite3_column_text(stmt, 2) : "(no description)");
    sqlite3_finalize(stmt);
    return ds.data;
}

/* Minimal scheduler: a 5-field cron spec (min hour dom month dow) with `*`,
   N, a-b, lists and step values (field/step), plus "N s|m|h|d" intervals. Next epoch
   (UTC-aligned minute) strictly after `now`, or 0 when the spec cannot be
   satisfied within a year. Reasons for existing: the previous code stored
   CURRENT_TIMESTAMP as next_run and fired every job whose last_run was NULL,
   so a job scheduled for 1 January fired the moment cron_tick ran. */
static bool cron_field_match(const char *field, int value, int min, int max) {
    if (!field || !*field) return false;
    if (strcmp(field, "*") == 0) return true;
    char buf[128];
    snprintf(buf, sizeof(buf), "%s", field);
    char *save = NULL;
    for (char *tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        int step = 1;
        char *slash = strchr(tok, '/');
        size_t base_len = slash ? (size_t)(slash - tok) : strlen(tok);
        char base[64];
        snprintf(base, sizeof(base), "%.*s", (int)base_len, tok);
        if (slash) { step = atoi(slash + 1); if (step <= 0) step = 1; }
        int lo, hi;
        if (strcmp(base, "*") == 0) { lo = min; hi = max; }
        else if (strchr(base, '-')) {
            char *dash = strchr(base, '-');
            *dash = '\0';
            lo = atoi(base);
            hi = atoi(dash + 1);
        } else {
            lo = atoi(base);
            hi = slash ? max : lo;
        }
        if (value < lo || value > hi) continue;
        if ((value - lo) % step == 0) return true;
    }
    return false;
}

static long long cron_next_after(const char *spec, time_t now) {
    if (!spec || !*spec) return 0;

    /* Interval form: "90s", "5m", "2h", "1d", "every 5m". */
    const char *iv = spec;
    if (strncmp(iv, "every ", 6) == 0) iv += 6;
    {
        char unit = 0;
        long n = 0;
        if (sscanf(iv, "%ld%c", &n, &unit) == 2 && n > 0) {
            long mult = 0;
            if (unit == 's') mult = 1;
            else if (unit == 'm') mult = 60;
            else if (unit == 'h') mult = 3600;
            else if (unit == 'd') mult = 86400;
            if (mult > 0) return (long long)(now + n * mult);
        }
    }

    char f[5][32];
    if (sscanf(spec, "%31s %31s %31s %31s %31s", f[0], f[1], f[2], f[3], f[4]) != 5) return 0;

    time_t t = now - (now % 60) + 60;
    for (int i = 0; i < 60 * 24 * 366; i++, t += 60) {
        struct tm tm;
        if (!gmtime_r(&t, &tm)) return 0;
        if (!cron_field_match(f[0], tm.tm_min, 0, 59)) continue;
        if (!cron_field_match(f[1], tm.tm_hour, 0, 23)) continue;
        if (!cron_field_match(f[2], tm.tm_mday, 1, 31)) continue;
        if (!cron_field_match(f[3], tm.tm_mon + 1, 1, 12)) continue;
        if (!cron_field_match(f[4], tm.tm_wday, 0, 6) &&
            !(tm.tm_wday == 0 && cron_field_match(f[4], 7, 0, 7))) continue;
        return (long long)t;
    }
    return 0;
}

static void cron_format_utc(long long epoch, char *out, size_t cap) {
    time_t t = (time_t)epoch;
    struct tm tm;
    if (!gmtime_r(&t, &tm)) { snprintf(out, cap, "%s", "1970-01-01 00:00:00"); return; }
    strftime(out, cap, "%Y-%m-%d %H:%M:%S", &tm);
}

int64_t belya_agent_cron_create(BelyaAgent *agent, const char *name, const char *schedule_cron, const char *prompt) {
    if (!agent || !agent->db || !name || !schedule_cron || !prompt) return -1;
    long long next_at = cron_next_after(schedule_cron, time(NULL));
    char next_buf[32];
    if (next_at > 0) cron_format_utc(next_at, next_buf, sizeof(next_buf));
    else snprintf(next_buf, sizeof(next_buf), "%s", "9999-12-31 23:59:59");

    const char *sql = "INSERT INTO cron_jobs (name, schedule_cron, prompt, next_run_at, is_active) "
                      "VALUES (?, ?, ?, ?, 1) "
                      "ON CONFLICT(name) DO UPDATE SET schedule_cron=excluded.schedule_cron, prompt=excluded.prompt, "
                      "next_run_at=excluded.next_run_at, is_active=1;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_text(stmt, 1, name, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 2, schedule_cron, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 3, prompt, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 4, next_buf, -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) return -1;
    belya_agent_log_timeline(agent, "cron_created", name);
    return (int64_t)sqlite3_last_insert_rowid(agent->db);
}

char *belya_agent_cron_list(BelyaAgent *agent) {
    if (!agent || !agent->db) return xstrdup("Cron database not active.");
    DynString ds = dyn_str_new();
    const char *sql = "SELECT id, name, schedule_cron, prompt, is_active, last_run_at, next_run_at FROM cron_jobs ORDER BY id ASC;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) return xstrdup("Failed to query cron jobs.");
    dyn_str_append(&ds, "=== Scheduled Cron Jobs ===\n");
    int count = 0;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        count++;
        int64_t cid = sqlite3_column_int64(stmt, 0);
        const char *name = (const char *)sqlite3_column_text(stmt, 1);
        const char *cron = (const char *)sqlite3_column_text(stmt, 2);
        const char *prompt = (const char *)sqlite3_column_text(stmt, 3);
        int active = sqlite3_column_int(stmt, 4);
        const char *lrun = (const char *)sqlite3_column_text(stmt, 5);
        const char *nrun = (const char *)sqlite3_column_text(stmt, 6);
        dyn_str_appendf(&ds, "[#%lld] [%s] '%s' (%s) | prompt: '%.60s...' | last_run: %s | next_run: %s\n",
            (long long)cid, active ? "active" : "paused", name ? name : "", cron ? cron : "",
            prompt ? prompt : "", lrun ? lrun : "never", nrun ? nrun : "pending");
    }
    sqlite3_finalize(stmt);
    if (count == 0) {
        dyn_str_append(&ds, "No cron jobs registered.\n");
    }
    return ds.data;
}

int belya_agent_cron_tick(BelyaAgent *agent, DynString *out_logs) {
    if (!agent || !agent->db) return 0;
    /* next_run_at is authoritative: a job whose last_run is NULL is NOT due
       just because it has never run (that fired far-future jobs immediately). */
    const char *sql = "SELECT id, name, schedule_cron, prompt FROM cron_jobs "
                      "WHERE is_active = 1 AND next_run_at IS NOT NULL AND next_run_at <= CURRENT_TIMESTAMP;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) return 0;
    int fired = 0;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        int64_t cid = sqlite3_column_int64(stmt, 0);
        const char *name = (const char *)sqlite3_column_text(stmt, 1);
        const char *prompt = (const char *)sqlite3_column_text(stmt, 3);
        fired++;
        if (out_logs) {
            dyn_str_appendf(out_logs, "[Cron Fired] Job '%s' (#%lld): %s\n", name ? name : "", (long long)cid, prompt ? prompt : "");
        }
        belya_agent_log_timeline(agent, "cron_fired", name ? name : "job");

        const char *spec = (const char *)sqlite3_column_text(stmt, 2);
        long long next_at = spec ? cron_next_after(spec, time(NULL)) : 0;
        char next_buf[32];
        if (next_at > 0) cron_format_utc(next_at, next_buf, sizeof(next_buf));
        else snprintf(next_buf, sizeof(next_buf), "%s", "9999-12-31 23:59:59");

        sqlite3_stmt *up = NULL;
        const char *up_sql = "UPDATE cron_jobs SET last_run_at = CURRENT_TIMESTAMP, "
                             "next_run_at = ? WHERE id = ?;";
        if (sqlite3_prepare_v2(agent->db, up_sql, -1, &up, NULL) == SQLITE_OK) {
            sqlite3_bind_text(up, 1, next_buf, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(up, 2, cid);
            sqlite3_step(up);
            sqlite3_finalize(up);
        }
    }
    sqlite3_finalize(stmt);
    return fired;
}

char *belya_agent_dream_sweep(BelyaAgent *agent) {
    if (!agent || !agent->db) return xstrdup("Memory database not active.");
    DynString ds = dyn_str_new();
    dyn_str_append(&ds, "=== Memory Consolidation & Auto-Dream Sweep ===\n");

    const char *sql = "SELECT session_id, role, content FROM session_messages "
                      "WHERE role = 'assistant' AND LENGTH(content) > 40 "
                      "ORDER BY id DESC LIMIT 10;";
    sqlite3_stmt *stmt = NULL;
    int consolidated = 0;
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const char *sid = (const char *)sqlite3_column_text(stmt, 0);
            const char *cnt = (const char *)sqlite3_column_text(stmt, 2);
            if (cnt && strlen(cnt) > 0) {
                char topic[128];
                snprintf(topic, sizeof(topic), "dream_insight_session_%s", sid ? sid : "general");
                belya_agent_persist_memory_scoped(agent, topic, cnt, "consolidation", "dream");
                consolidated++;
            }
        }
        sqlite3_finalize(stmt);
    }

    sqlite3_wal_checkpoint_v2(agent->db, NULL, SQLITE_CHECKPOINT_TRUNCATE, NULL, NULL);

    dyn_str_appendf(&ds, "Consolidated %d salient conversation turns into long-term biological memory.\n", consolidated);
    dyn_str_append(&ds, "WAL checkpoint truncated; FTS5 indices updated.\n");
    belya_agent_log_timeline(agent, "dream_sweep", "Auto-dream consolidated cross-session memories");
    return ds.data;
}

bool belya_agent_create_checkpoint(BelyaAgent *agent, const char *label) {
    if (!agent || !agent->db) return false;

    char sha[128] = {0};
    FILE *p = popen("git stash create 2>/dev/null", "r");
    if (p) {
        if (fgets(sha, sizeof(sha), p)) {
            sha[strcspn(sha, "\r\n")] = '\0';
        }
        pclose(p);
    }

    if (strlen(sha) == 0) {
        FILE *p2 = popen("git rev-parse HEAD 2>/dev/null", "r");
        if (p2) {
            if (fgets(sha, sizeof(sha), p2)) {
                sha[strcspn(sha, "\r\n")] = '\0';
            }
            pclose(p2);
        }
    }

    if (strlen(sha) == 0) {
        strncpy(sha, "clean_working_tree", sizeof(sha) - 1);
    }

    sqlite3_stmt *stmt;
    const char *sql = "INSERT INTO agent_checkpoints (label, git_tree_sha, turn_id, msg_count) VALUES (?, ?, ?, ?);";
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, label ? label : "checkpoint", -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, sha, -1, SQLITE_STATIC);
        sqlite3_bind_int(stmt, 3, (int)agent->turn_count);
        sqlite3_bind_int(stmt, 4, (int)agent->msg_count);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }

    char log_summary[256];
    snprintf(log_summary, sizeof(log_summary), "Checkpoint: '%s' [Turn %zu | Msg %zu | SHA: %.8s]",
        label ? label : "auto", agent->turn_count, agent->msg_count, sha);
    belya_agent_log_timeline(agent, "checkpoint_created", log_summary);
    return true;
}

bool belya_agent_rollback_to_checkpoint(BelyaAgent *agent, const char *checkpoint_id) {
    if (!agent || !agent->db) return false;
    sqlite3_stmt *stmt;
    const char *sql = NULL;
    if (checkpoint_id && strlen(checkpoint_id) > 0) {
        sql = "SELECT id, label, git_tree_sha, msg_count FROM agent_checkpoints WHERE id = ? OR label = ? ORDER BY id DESC LIMIT 1;";
    } else {
        sql = "SELECT id, label, git_tree_sha, msg_count FROM agent_checkpoints ORDER BY id DESC LIMIT 1;";
    }

    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) return false;

    if (checkpoint_id && strlen(checkpoint_id) > 0) {
        sqlite3_bind_text(stmt, 1, checkpoint_id, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, checkpoint_id, -1, SQLITE_STATIC);
    }

    if (sqlite3_step(stmt) != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        return false;
    }

    int cid = sqlite3_column_int(stmt, 0);
    const char *label = (const char *)sqlite3_column_text(stmt, 1);
    const char *sha = (const char *)sqlite3_column_text(stmt, 2);
    int target_msg_count = sqlite3_column_int(stmt, 3);

    if (sha && is_valid_hex_sha(sha)) {
        char cmd[256];
        snprintf(cmd, sizeof(cmd), "git checkout %s -- . 2>/dev/null || git restore --source=%s . 2>/dev/null", sha, sha);
        int ret = system(cmd);
        (void)ret;
    }

    if (target_msg_count > 0 && (size_t)target_msg_count < agent->msg_count) {
        for (size_t i = target_msg_count; i < agent->msg_count; i++) {
            free_single_message(&agent->messages[i]);
        }
        agent->msg_count = target_msg_count;
    }

    char log_summary[256];
    snprintf(log_summary, sizeof(log_summary), "Rollback to checkpoint #%d '%s' (Restored to %d messages)",
        cid, label ? label : "", target_msg_count);
    belya_agent_log_timeline(agent, "checkpoint_rollback", log_summary);

    sqlite3_finalize(stmt);
    return true;
}

char *belya_agent_list_checkpoints(BelyaAgent *agent) {
    if (!agent || !agent->db) return xstrdup("Checkpoint store not active.");
    sqlite3_stmt *stmt;
    const char *sql = "SELECT id, label, git_tree_sha, turn_id, msg_count, created_at FROM agent_checkpoints ORDER BY id DESC LIMIT 15;";
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        return xstrdup("Failed to query checkpoints table.");
    }

    DynString ds = dyn_str_new();
    dyn_str_append(&ds, "=== Agent Git & History Checkpoints ===\n");
    size_t count = 0;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        int id = sqlite3_column_int(stmt, 0);
        const char *lbl = (const char *)sqlite3_column_text(stmt, 1);
        const char *sha = (const char *)sqlite3_column_text(stmt, 2);
        int turn = sqlite3_column_int(stmt, 3);
        int msgs = sqlite3_column_int(stmt, 4);
        const char *ts = (const char *)sqlite3_column_text(stmt, 5);

        dyn_str_appendf(&ds, "• [#%d] \"%s\" | Turn: %d | Msgs: %d | SHA: %.8s | Created: %s\n",
            id, lbl ? lbl : "auto", turn, msgs, sha ? sha : "", ts ? ts : "");
        count++;
    }
    sqlite3_finalize(stmt);
    if (count == 0) dyn_str_append(&ds, "No checkpoints recorded yet. Use /checkpoint <label> to record state.");
    return ds.data;
}

bool belya_agent_export_trajectory(BelyaAgent *agent, const char *session_id, const char *out_path) {
    if (!agent) return false;

    char default_path[256];
    if (!out_path || strlen(out_path) == 0) {
        time_t now = time(NULL);
        struct tm *tm = gmtime(&now);
        strftime(default_path, sizeof(default_path), "trajectory_%Y%m%d_%H%M%S.jsonl", tm);
        out_path = default_path;
    }

    FILE *f = fopen(out_path, "a");
    if (!f) return false;

    JsonValue *root = json_create_object();
    JsonValue *msgs_arr = json_create_array();

    if (session_id && strlen(session_id) > 0 && agent->db) {
        sqlite3_stmt *stmt;
        const char *sql = "SELECT role, content, tool_call_id, tool_calls_json FROM session_messages WHERE session_id = ? ORDER BY idx ASC;";
        if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, session_id, -1, SQLITE_STATIC);
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const char *role = (const char *)sqlite3_column_text(stmt, 0);
                const char *content = (const char *)sqlite3_column_text(stmt, 1);
                const char *tid = (const char *)sqlite3_column_text(stmt, 2);
                const char *tc_json = (const char *)sqlite3_column_text(stmt, 3);

                JsonValue *m = json_create_object();
                json_obj_add(m, "role", json_create_string(role ? role : "user"));
                json_obj_add(m, "content", json_create_string(content ? content : ""));
                if (tid && strlen(tid) > 0) {
                    json_obj_add(m, "tool_call_id", json_create_string(tid));
                }
                if (tc_json && strlen(tc_json) > 0) {
                    JsonValue *tcs = json_parse(tc_json);
                    if (tcs) json_obj_add(m, "tool_calls", tcs);
                }
                json_arr_add(msgs_arr, m);
            }
            sqlite3_finalize(stmt);
        }
    } else {
        for (size_t i = 0; i < agent->msg_count; i++) {
            JsonValue *m = json_create_object();
            json_obj_add(m, "role", json_create_string(agent->messages[i].role));
            json_obj_add(m, "content", json_create_string(agent->messages[i].content ? agent->messages[i].content : ""));
            if (agent->messages[i].tool_call_id) {
                json_obj_add(m, "tool_call_id", json_create_string(agent->messages[i].tool_call_id));
            }
            if (agent->messages[i].tool_calls && agent->messages[i].tool_call_count > 0) {
                JsonValue *tcs = json_create_array();
                for (size_t k = 0; k < agent->messages[i].tool_call_count; k++) {
                    JsonValue *tc = json_create_object();
                    json_obj_add(tc, "id", json_create_string(agent->messages[i].tool_calls[k].id));
                    json_obj_add(tc, "type", json_create_string("function"));
                    JsonValue *fn = json_create_object();
                    json_obj_add(fn, "name", json_create_string(agent->messages[i].tool_calls[k].name));
                    json_obj_add(fn, "arguments", json_create_string(agent->messages[i].tool_calls[k].arguments_json));
                    json_obj_add(tc, "function", fn);
                    json_arr_add(tcs, tc);
                }
                json_obj_add(m, "tool_calls", tcs);
            }
            json_arr_add(msgs_arr, m);
        }
    }

    json_obj_add(root, "messages", msgs_arr);
    char *serialized = json_serialize(root);
    if (serialized) {
        fprintf(f, "%s\n", serialized);
        free(serialized);
    }
    json_free(root);
    fclose(f);

    char summary[512];
    snprintf(summary, sizeof(summary), "Trajectory exported to %s", out_path);
    belya_agent_log_timeline(agent, "trajectory_exported", summary);
    return true;
}

typedef struct {
    char *role;
    char *content;
} ExportMessage;

static void export_messages_free(ExportMessage *msgs, size_t count) {
    if (!msgs) return;
    for (size_t i = 0; i < count; i++) {
        free(msgs[i].role);
        free(msgs[i].content);
    }
    free(msgs);
}

static bool export_messages_push(ExportMessage **msgs, size_t *count, size_t *cap, const char *role, const char *content) {
    if (*count == *cap) {
        size_t next = (*cap) ? (*cap) * 2 : 64;
        ExportMessage *grown = realloc(*msgs, next * sizeof(*grown));
        if (!grown) return false;
        *msgs = grown;
        *cap = next;
    }
    (*msgs)[*count].role = xstrdup(role ? role : "");
    (*msgs)[*count].content = xstrdup(content ? content : "");
    if (!(*msgs)[*count].role || !(*msgs)[*count].content) return false;
    (*count)++;
    return true;
}

/* Load the transcript to export: the named session, else the most recently
 * written session in the database, else the in-memory transcript.
 * Both CLI exporters used to read only agent->messages, which is empty for the
 * freshly initialised agent that --export-dpo/--export-sharegpt create, so a
 * real run produced an empty file (DPO: exit 1, 0 bytes; ShareGPT: an empty
 * conversations array). */
static ExportMessage *export_load_messages(BelyaAgent *agent, const char *session_id, size_t *out_count) {
    *out_count = 0;
    if (!agent) return NULL;

    ExportMessage *msgs = NULL;
    size_t count = 0;
    size_t cap = 0;
    char resolved[256] = {0};

    if (agent->db) {
        if (session_id && session_id[0] != '\0') {
            snprintf(resolved, sizeof(resolved), "%s", session_id);
        } else {
            sqlite3_stmt *q = NULL;
            if (sqlite3_prepare_v2(agent->db,
                    "SELECT session_id FROM session_messages GROUP BY session_id ORDER BY MAX(id) DESC LIMIT 1;",
                    -1, &q, NULL) == SQLITE_OK) {
                if (sqlite3_step(q) == SQLITE_ROW) {
                    const char *sid = (const char *)sqlite3_column_text(q, 0);
                    if (sid) snprintf(resolved, sizeof(resolved), "%s", sid);
                }
                sqlite3_finalize(q);
            }
        }
    }

    if (resolved[0] != '\0' && agent->db) {
        sqlite3_stmt *stmt = NULL;
        if (sqlite3_prepare_v2(agent->db,
                "SELECT role, content FROM session_messages WHERE session_id = ? ORDER BY idx ASC, id ASC;",
                -1, &stmt, NULL) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, resolved, -1, SQLITE_TRANSIENT);
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const char *role = (const char *)sqlite3_column_text(stmt, 0);
                const char *content = (const char *)sqlite3_column_text(stmt, 1);
                if (!export_messages_push(&msgs, &count, &cap, role, content)) break;
            }
            sqlite3_finalize(stmt);
        }
    }

    if (count == 0) {
        for (size_t i = 0; i < agent->msg_count; i++) {
            if (!export_messages_push(&msgs, &count, &cap, agent->messages[i].role, agent->messages[i].content)) break;
        }
    }

    *out_count = count;
    return msgs;
}

bool belya_agent_export_sharegpt(BelyaAgent *agent, const char *session_id, const char *out_path) {
    if (!agent) return false;

    char default_path[256];
    if (!out_path || strlen(out_path) == 0) {
        time_t now = time(NULL);
        struct tm *tm = gmtime(&now);
        strftime(default_path, sizeof(default_path), "sharegpt_%Y%m%d_%H%M%S.jsonl", tm);
        out_path = default_path;
    }

    size_t msg_count = 0;
    ExportMessage *msgs = export_load_messages(agent, session_id, &msg_count);

    FILE *f = fopen(out_path, "a");
    if (!f) {
        export_messages_free(msgs, msg_count);
        return false;
    }

    JsonValue *root = json_create_object();
    JsonValue *convs_arr = json_create_array();

    for (size_t i = 0; i < msg_count; i++) {
        const char *from_role = "gpt";
        if (!msgs[i].role || strcmp(msgs[i].role, "system") == 0) from_role = "system";
        else if (strcmp(msgs[i].role, "user") == 0) from_role = "human";
        else if (strcmp(msgs[i].role, "assistant") == 0) from_role = "gpt";
        else if (strcmp(msgs[i].role, "tool") == 0) from_role = "tool";

        JsonValue *m = json_create_object();
        json_obj_add(m, "from", json_create_string(from_role));
        json_obj_add(m, "value", json_create_string(msgs[i].content ? msgs[i].content : ""));
        json_arr_add(convs_arr, m);
    }

    json_obj_add(root, "conversations", convs_arr);
    char *serialized = json_serialize(root);
    if (serialized) {
        fprintf(f, "%s\n", serialized);
        free(serialized);
    }
    json_free(root);
    fclose(f);

    if (msg_count > 0) {
        char summary[512];
        snprintf(summary, sizeof(summary), "ShareGPT trajectory exported to %s", out_path);
        belya_agent_log_timeline(agent, "sharegpt_exported", summary);
    }
    export_messages_free(msgs, msg_count);
    /* An empty export is not a success: the file exists but carries nothing. */
    return msg_count > 0;
}

bool belya_agent_export_dpo(BelyaAgent *agent, const char *session_id, const char *out_path) {
    if (!agent) return false;

    char default_path[256];
    if (!out_path || strlen(out_path) == 0) {
        time_t now = time(NULL);
        struct tm *tm = gmtime(&now);
        strftime(default_path, sizeof(default_path), "dpo_%Y%m%d_%H%M%S.jsonl", tm);
        out_path = default_path;
    }

    size_t msg_count = 0;
    ExportMessage *msgs = export_load_messages(agent, session_id, &msg_count);

    FILE *f = fopen(out_path, "a");
    if (!f) {
        export_messages_free(msgs, msg_count);
        return false;
    }

    int emitted_pairs = 0;

    // Scan the transcript for preference triples (prompt, chosen, rejected)
    for (size_t i = 0; i < msg_count; i++) {
        if (!msgs[i].role || strcmp(msgs[i].role, "user") != 0) continue;
        const char *prompt_text = msgs[i].content ? msgs[i].content : "";

        const char *chosen_text = NULL;
        const char *rejected_text = NULL;

        // Inspect subsequent assistant and tool responses for failure-recovery or final solution
        for (size_t j = i + 1; j < msg_count; j++) {
            if (msgs[j].role && strcmp(msgs[j].role, "user") == 0) break;

            if (msgs[j].role && strcmp(msgs[j].role, "tool") == 0) {
                const char *tc = msgs[j].content;
                if (tc && (strstr(tc, "Error:") || strstr(tc, "FAILED") || strstr(tc, "denied"))) {
                    // Preceding assistant turn produced a rejected attempt
                    if (j > 0 && msgs[j - 1].role && strcmp(msgs[j - 1].role, "assistant") == 0) {
                        rejected_text = msgs[j - 1].content;
                    }
                }
            } else if (msgs[j].role && strcmp(msgs[j].role, "assistant") == 0) {
                chosen_text = msgs[j].content;
            }
        }

        if (!chosen_text) continue;
        if (!rejected_text) {
            rejected_text = "I am unable to complete this request or resolve the specified task.";
        }

        JsonValue *pair = json_create_object();
        json_obj_add(pair, "prompt", json_create_string(prompt_text));
        json_obj_add(pair, "chosen", json_create_string(chosen_text));
        json_obj_add(pair, "rejected", json_create_string(rejected_text));

        char *serialized = json_serialize(pair);
        if (serialized) {
            fprintf(f, "%s\n", serialized);
            free(serialized);
            emitted_pairs++;
        }
        json_free(pair);
    }

    fclose(f);

    if (emitted_pairs > 0) {
        char summary[512];
        snprintf(summary, sizeof(summary), "DPO dataset (%d pairs) exported to %s", emitted_pairs, out_path);
        belya_agent_log_timeline(agent, "dpo_exported", summary);
    }
    export_messages_free(msgs, msg_count);
    /* A zero-pair export used to return true and leave a 0-byte file. */
    return emitted_pairs > 0;
}

char *belya_agent_search_conversations(BelyaAgent *agent, const char *query) {
    if (!agent || !agent->db) return xstrdup("Database not available for conversation history search.");
    if (!query || strlen(query) == 0) return xstrdup("Error: Missing query string for conversation search.");

    DynString out = dyn_str_new();
    sqlite3_stmt *stmt;
    const char *sql = "SELECT s.id, s.title, s.created_at, m.role, m.content "
                      "FROM session_messages m JOIN sessions s ON m.session_id = s.id "
                      "WHERE m.content LIKE ? AND m.role IN ('user', 'assistant') "
                      "ORDER BY m.id DESC LIMIT 10;";

    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) == SQLITE_OK) {
        char pattern[512];
        snprintf(pattern, sizeof(pattern), "%%%s%%", query);
        sqlite3_bind_text(stmt, 1, pattern, -1, SQLITE_STATIC);

        dyn_str_appendf(&out, "=== Historical Conversation Search Results for '%s' ===\n\n", query);
        int matches = 0;
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            matches++;
            const char *sid = (const char *)sqlite3_column_text(stmt, 0);
            const char *title = (const char *)sqlite3_column_text(stmt, 1);
            const char *ts = (const char *)sqlite3_column_text(stmt, 2);
            const char *role = (const char *)sqlite3_column_text(stmt, 3);
            const char *content = (const char *)sqlite3_column_text(stmt, 4);

            dyn_str_appendf(&out, "[Session: %s (%s) | %s]\n%s: %s\n\n",
                sid ? sid : "unknown", title ? title : "session", ts ? ts : "",
                role ? role : "msg", content ? content : "");
        }
        sqlite3_finalize(stmt);

        if (matches == 0) {
            dyn_str_append(&out, "No matching past conversations found for query.");
        }
    } else {
        dyn_str_append(&out, "Error querying past conversation messages.");
    }

    return out.data;
}

/* The tools array borrows each schema's `parameters` object from the agent.
   Freeing it outright leaves agent->schemas[] pointing at freed memory, so the
   next step rebuilds tools from a dangling pointer and agent_free() double-frees
   it. Detach the borrowed subtree before releasing the wrapper. */
void belya_agent_release_tools(JsonValue *tools) {
    if (!tools) return;
    if (tools->type == JSON_ARRAY) {
        for (size_t i = 0; i < tools->u.array.count; i++) {
            JsonValue *t = tools->u.array.items[i];
            if (!t || t->type != JSON_OBJECT) continue;
            JsonValue *fn = json_obj_get(t, "function");
            if (!fn || fn->type != JSON_OBJECT) continue;
            for (size_t k = 0; k < fn->u.object.count; k++) {
                if (fn->u.object.members[k].key &&
                    strcmp(fn->u.object.members[k].key, "parameters") == 0) {
                    fn->u.object.members[k].value = NULL;
                }
            }
        }
    }
    json_free(tools);
}

/* Assemble the two halves of one model request: messages (system prefix,
   history, ephemeral skill/telemetry injections) and the tool schema array.
   belya_agent_step() and `almaz --dump-prompt` both call this, so the dump is
   the real request by construction. Caller owns both arrays.
   In dump mode the self-telemetry line carries frozen PID/RSS values so two
   builds can be diffed without process noise. */
void belya_agent_build_request(BelyaAgent *agent, JsonValue **out_messages, JsonValue **out_tools) {
    if (out_messages) *out_messages = NULL;
    if (out_tools) *out_tools = NULL;
    if (!agent) return;

    // Zone 3: Match active procedural skill on recent user prompt
    const char *last_user_prompt = NULL;
    for (ssize_t ui = (ssize_t)agent->msg_count - 1; ui >= 0; ui--) {
        if (agent->messages[ui].role && strcmp(agent->messages[ui].role, "user") == 0) {
            last_user_prompt = agent->messages[ui].content;
            break;
        }
    }
    char *active_skill = last_user_prompt ? belya_agent_match_skill_for_prompt(agent, last_user_prompt) : NULL;

    // 1. Build messages array (Zone 1 Pinned Prefix, Zone 2 Append-Only History, Zone 3 Ephemeral Injection)
    JsonValue *messages_arr = json_create_array();
    for (size_t i = 0; i < agent->msg_count; i++) {
        JsonValue *m = json_create_object();
        json_obj_add(m, "role", json_create_string(agent->messages[i].role));
        if (i == 0) {
            bool use_anthropic_cache_blocks = false;
            if (agent->gateway && agent->gateway->prompt_caching && agent->gateway->endpoint) {
                if (strstr(agent->gateway->endpoint, "openrouter.ai") != NULL ||
                    strstr(agent->gateway->endpoint, "anthropic.com") != NULL ||
                    strstr(agent->gateway->endpoint, "anthropic") != NULL) {
                    use_anthropic_cache_blocks = true;
                }
            }

            const char *raw_sys = agent->messages[0].content ? agent->messages[0].content : "";
            const char *existing_boundary = strstr(raw_sys, SYSTEM_PROMPT_DYNAMIC_BOUNDARY);

            DynString static_part = dyn_str_new();
            DynString dynamic_part = dyn_str_new();
            if (existing_boundary) {
                dyn_str_append_len(&static_part, raw_sys, (size_t)(existing_boundary - raw_sys));
                dyn_str_append(&dynamic_part, existing_boundary);
                if (dynamic_part.len > 0 && dynamic_part.data[dynamic_part.len - 1] != '\n') {
                    dyn_str_append(&dynamic_part, "\n");
                }
            } else {
                dyn_str_append(&static_part, raw_sys);
                dyn_str_append(&dynamic_part, SYSTEM_PROMPT_DYNAMIC_BOUNDARY);
            }
            if (agent->gateway && agent->gateway->model) {
                const char *provider = provider_label(agent->gateway->endpoint);
                dyn_str_appendf(&dynamic_part, "Active Model: %s (Provider: %s).\nWhen asked what model, LLM, or backend you are currently running, identify yourself as Almaz powered by '%s' via %s.\n",
                                agent->gateway->model, provider, agent->gateway->model, provider);
            }

            if (strstr(dynamic_part.data, "=== Repository Factsheet") == NULL) {
                dyn_str_append(&dynamic_part, "\n=== Repository Factsheet (Auto-Detected) ===\n");
                if (access("Makefile", F_OK) == 0) {
                    dyn_str_append(&dynamic_part, "Project Engine: C/POSIX Makefile\nPrimary Verification: 'make test'\n");
                } else if (access("Cargo.toml", F_OK) == 0) {
                    dyn_str_append(&dynamic_part, "Project Engine: Rust / Cargo\nPrimary Verification: 'cargo test'\n");
                } else if (access("package.json", F_OK) == 0) {
                    dyn_str_append(&dynamic_part, "Project Engine: Node / TypeScript\nPrimary Verification: 'npm test'\n");
                } else if (access("CMakeLists.txt", F_OK) == 0) {
                    dyn_str_append(&dynamic_part, "Project Engine: CMake\nPrimary Verification: 'ctest'\n");
                } else if (access("go.mod", F_OK) == 0) {
                    dyn_str_append(&dynamic_part, "Project Engine: Go Module\nPrimary Verification: 'go test ./...'\n");
                } else if (access("pyproject.toml", F_OK) == 0) {
                    dyn_str_append(&dynamic_part, "Project Engine: Python\nPrimary Verification: 'pytest'\n");
                }

                FILE *gh = fopen(".git/HEAD", "r");
                if (gh) {
                    char head_buf[256];
                    if (fgets(head_buf, sizeof(head_buf), gh)) {
                        char *nl = strchr(head_buf, '\n');
                        if (nl) *nl = '\0';
                        char *cr = strchr(head_buf, '\r');
                        if (cr) *cr = '\0';
                        if (strncmp(head_buf, "ref: refs/heads/", 16) == 0) {
                            dyn_str_appendf(&dynamic_part, "Git Branch: %s\n", head_buf + 16);
                        } else if (strlen(head_buf) > 0) {
                            head_buf[10] = '\0';
                            dyn_str_appendf(&dynamic_part, "Git Commit: %s (detached)\n", head_buf);
                        }
                    }
                    fclose(gh);
                }

                if (agent->user_data) {
                    char *repo_map = belya_harness_generate_repo_map((BelyaHarness *)agent->user_data, 350);
                    if (repo_map) {
                        dyn_str_appendf(&dynamic_part, "\n=== Architecture & Symbol Skeleton ===\n%s\n", repo_map);
                        free(repo_map);
                    }
                }
            }

            if (use_anthropic_cache_blocks) {
                JsonValue *content_arr = json_create_array();

                // Block 1: Static prefix with cache_control
                JsonValue *b1 = json_create_object();
                json_obj_add(b1, "type", json_create_string("text"));
                json_obj_add(b1, "text", json_create_string(static_part.data));
                JsonValue *cc1 = json_create_object();
                json_obj_add(cc1, "type", json_create_string("ephemeral"));
                json_obj_add(b1, "cache_control", cc1);
                json_arr_add(content_arr, b1);

                // Block 2: Dynamic suffix without cache_control
                JsonValue *b2 = json_create_object();
                json_obj_add(b2, "type", json_create_string("text"));
                json_obj_add(b2, "text", json_create_string(dynamic_part.data));
                json_arr_add(content_arr, b2);

                json_obj_add(m, "content", content_arr);
            } else {
                DynString sys_content = dyn_str_new();
                dyn_str_append(&sys_content, static_part.data);
                dyn_str_append(&sys_content, dynamic_part.data);
                json_obj_add(m, "content", json_create_string(sys_content.data));
                dyn_str_free(&sys_content);

                // Prompt Caching breakpoint on system instruction (Zone 1 Pinned Prefix)
                if (agent->gateway && agent->gateway->prompt_caching) {
                    JsonValue *cc = json_create_object();
                    json_obj_add(cc, "type", json_create_string("ephemeral"));
                    json_obj_add(m, "cache_control", cc);
                }
            }
            dyn_str_free(&static_part);
            dyn_str_free(&dynamic_part);
        } else {
            json_obj_add(m, "content", json_create_string(agent->messages[i].content));
        }
        if (agent->messages[i].tool_call_id) {
            json_obj_add(m, "tool_call_id", json_create_string(agent->messages[i].tool_call_id));
        }

        if (agent->messages[i].tool_calls && agent->messages[i].tool_call_count > 0) {
            JsonValue *tcs = json_create_array();
            for (size_t k = 0; k < agent->messages[i].tool_call_count; k++) {
                JsonValue *tc = json_create_object();
                json_obj_add(tc, "id", json_create_string(agent->messages[i].tool_calls[k].id));
                json_obj_add(tc, "type", json_create_string("function"));
                JsonValue *fn = json_create_object();
                json_obj_add(fn, "name", json_create_string(agent->messages[i].tool_calls[k].name));
                json_obj_add(fn, "arguments", json_create_string(agent->messages[i].tool_calls[k].arguments_json));
                json_obj_add(tc, "function", fn);
                json_arr_add(tcs, tc);
            }
            json_obj_add(m, "tool_calls", tcs);
        }
        json_arr_add(messages_arr, m);
    }

    // Zone 3: Inject matched procedural skill ephemeral guidance into messages_arr
    if (active_skill) {
        JsonValue *sk_msg = json_create_object();
        json_obj_add(sk_msg, "role", json_create_string("system"));
        DynString sk_ds = dyn_str_new();
        dyn_str_append(&sk_ds, "=== Active Procedural Skill Guidance ===\n");
        dyn_str_append(&sk_ds, active_skill);
        dyn_str_append(&sk_ds, "\nFollow these procedural instructions precisely for this turn.");
        json_obj_add(sk_msg, "content", json_create_string(sk_ds.data));
        dyn_str_free(&sk_ds);
        json_arr_add(messages_arr, sk_msg);
        free(active_skill);
    }

    // Zone 3b: Inject Ephemeral Self-Telemetry & Proprioception Banner
    {
        JsonValue *telem_msg = json_create_object();
        json_obj_add(telem_msg, "role", json_create_string("system"));
        DynString telem_ds = dyn_str_new();
        size_t est_tok = belya_agent_total_tokens(agent);
        size_t max_tok = agent->max_context_tokens > 0 ? agent->max_context_tokens : 128000;
        double tok_pct = ((double)est_tok / (double)max_tok) * 100.0;
        size_t total_tools = agent->lifetime_tool_calls;
        double success_rate = almaz_success_rate(agent) * 100.0;   /* R4: unified */

        dyn_str_append(&telem_ds, "=== Almaz Internal Self-Telemetry & Proprioception ===\n");
        int telem_pid = agent->prompt_dump_mode ? 0 : (int)getpid();
        double telem_rss = agent->prompt_dump_mode ? 0.0 : belya_get_current_rss_mb();
        dyn_str_appendf(&telem_ds, "PID: %d | Host: %s | Active RSS: %.2f MB | Turn: %zu (Lifetime: %zu) | Context: ~%zu / %zu tokens (%.1f%%) | Registered Tools: %zu\n",
            telem_pid,
#if defined(__APPLE__)
            "macOS (Darwin)",
#elif defined(__linux__)
            "Linux (POSIX)",
#else
            "POSIX",
#endif
            telem_rss,
            agent->turn_count,
            agent->lifetime_turns,
            est_tok,
            max_tok,
            tok_pct,
            agent->schema_count);
        dyn_str_appendf(&telem_ds, "Affective State: Confidence: %.2f | Frustration: %.2f | Lifetime Tool Calls: %zu | Tool Success Rate: %.1f%% (%zu/%zu)\n",
            (double)agent->confidence,
            (double)agent->frustration,
            agent->lifetime_tool_calls,
            success_rate,
            agent->lifetime_successes,
            total_tools);
        if (agent->frustration >= 0.60f) {
            dyn_str_appendf(&telem_ds, "AFFECTIVE WARNING: High cognitive frustration detected (%.2f). Pause speculative multi-step operations and verify baseline facts before proceeding.\n", (double)agent->frustration);
        }
        /* M2.1/R6(a): escalation driven by the MEASURED metric, so these tiers
           are actually reachable (the self-reported frustration is pinned). */
        {
            float distress = almaz_agent_distress(agent);
            if (distress >= 0.80f) {
                dyn_str_appendf(&telem_ds, "AFFECTIVE WARNING (SEVERE): measured recent form %.2f over %zu observations. STOP the multi-step plan, report your current state, and request guidance before continuing.\n", (double)agent->recent_form, agent->recent_form_samples);
            } else if (distress >= 0.60f) {
                dyn_str_appendf(&telem_ds, "AFFECTIVE WARNING: measured recent form %.2f. Pause speculative multi-step operations and verify baseline facts before proceeding.\n", (double)agent->recent_form);
            } else if (distress >= 0.35f) {
                dyn_str_appendf(&telem_ds, "AFFECTIVE NOTICE: measured recent form %.2f. Shrink scope and VERIFY with a read/check step before any further speculative edit.\n", (double)agent->recent_form);
            }
        }
        dyn_str_append(&telem_ds, "Operational Rule: Monitor your turn budget and memory footprint. Verify changes before concluding.");
        json_obj_add(telem_msg, "content", json_create_string(telem_ds.data));
        dyn_str_free(&telem_ds);
        json_arr_add(messages_arr, telem_msg);
    }

    // If model does not support API tools (like deepseek-r1 or local falcon in Ollama), inject tool instructions in system message
    if (agent->gateway && agent->gateway->model &&
        (strstr(agent->gateway->model, "deepseek-r1") != NULL ||
         strstr(agent->gateway->model, "falcon") != NULL ||
         strstr(agent->gateway->model, "Falcon") != NULL) &&
        agent->schema_count > 0) {
        JsonValue *tool_guide_msg = json_create_object();
        json_obj_add(tool_guide_msg, "role", json_create_string("system"));
        DynString tg = dyn_str_new();
        dyn_str_append(&tg, "=== Available Tools ===\nTo execute an action, output a JSON object or ```bash codeblock:\n");
        for (size_t s = 0; s < agent->schema_count; s++) {
            dyn_str_appendf(&tg, "- %s: %s\n", agent->schemas[s].name, agent->schemas[s].description);
        }
        dyn_str_append(&tg, "\nExample: {\"name\": \"bash\", \"arguments\": {\"command\": \"ls -la\"}}\n");
        json_obj_add(tool_guide_msg, "content", json_create_string(tg.data));
        dyn_str_free(&tg);
        json_arr_add(messages_arr, tool_guide_msg);
    }

    // 2. Build Tool definitions schema
    JsonValue *tools_arr = json_create_array();
    for (size_t i = 0; i < agent->schema_count; i++) {
        JsonValue *t = json_create_object();
        json_obj_add(t, "type", json_create_string("function"));
        JsonValue *fn = json_create_object();
        json_obj_add(fn, "name", json_create_string(agent->schemas[i].name));
        json_obj_add(fn, "description", json_create_string(agent->schemas[i].description));
        json_obj_add(fn, "parameters", agent->schemas[i].parameters_schema);
        json_obj_add(t, "function", fn);

        // Prompt Caching breakpoint on last tool schema
        if (i == agent->schema_count - 1 && agent->gateway && agent->gateway->prompt_caching) {
            JsonValue *cc = json_create_object();
            json_obj_add(cc, "type", json_create_string("ephemeral"));
            json_obj_add(t, "cache_control", cc);
        }

        json_arr_add(tools_arr, t);
    }

    if (out_messages) *out_messages = messages_arr;
    if (out_tools) *out_tools = tools_arr;
}

ModelGatewayResponse belya_agent_step(BelyaAgent *agent) {
    /* M2.1/R6(a): one decay step per turn so a stale bad streak fades. */
    almaz_agent_recent_form_decay(agent);
    // Auto-save: save before compaction drops messages, and on turn interval
    if (agent->auto_save_interval > 0 && agent->db) {
        bool should_save = false;
        if (agent->msg_count > 1) {
            if (agent->max_context_messages > 0 && agent->msg_count > agent->max_context_messages)
                should_save = true;
            size_t est_tokens = belya_agent_total_tokens(agent);
            size_t budget = agent->max_context_tokens > 0 ? agent->max_context_tokens : 128000;
            if (est_tokens > ((budget / 100) * 80) && agent->msg_count > 10)
                should_save = true;
        }
        if (agent->turns_since_save >= agent->auto_save_interval)
            should_save = true;
        if (should_save) {
            time_t now = time(NULL);
            struct tm *tm = gmtime(&now);
            char sid[96];
            strftime(sid, sizeof(sid), "auto_%Y%m%d_%H%M%S", tm);
            const char *title = NULL;
            for (size_t i = 1; i < agent->msg_count; i++) {
                if (agent->messages[i].role && strcmp(agent->messages[i].role, "user") == 0 &&
                    agent->messages[i].content && strlen(agent->messages[i].content) > 0) {
                    title = agent->messages[i].content;
                    break;
                }
            }
            char short_title[128];
            if (title) {
                size_t tlen = strlen(title);
                if (tlen > 100) { memcpy(short_title, title, 97); short_title[97] = '.'; short_title[98] = '.'; short_title[99] = '.'; short_title[100] = '\0'; }
                else { snprintf(short_title, sizeof(short_title), "%s", title); }
            } else {
                snprintf(short_title, sizeof(short_title), "Auto-save turn %zu", agent->turn_count);
            }
            if (belya_agent_save_session(agent, sid, short_title)) {
                char auto_msg[96];
                snprintf(auto_msg, sizeof(auto_msg), "Session auto-saved (turn %zu)", agent->turn_count);
                belya_agent_log_timeline(agent, "auto_save", auto_msg);
                sqlite3_wal_checkpoint_v2(agent->db, NULL, SQLITE_CHECKPOINT_PASSIVE, NULL, NULL);
            }
            agent->turns_since_save = 0;
        }
    }
    // Check if context window auto-pruning or token budget compaction is needed
    if (agent->msg_count > 1) {
        bool needs_compaction = false;
        size_t keep = 10;  // default
        const char *reason = NULL;

        if (agent->max_context_messages > 0 && agent->msg_count > agent->max_context_messages) {
            keep = agent->max_context_messages > 20 ? 20 : agent->max_context_messages / 2;
            needs_compaction = true;
            reason = "message count limit";
        }
        size_t est_tokens = belya_agent_total_tokens(agent);
        size_t budget = agent->max_context_tokens > 0 ? agent->max_context_tokens : 128000;
        size_t token_threshold = (budget >= 128000) ? 96000 : ((budget / 100) * agent->compaction_percent);
        if (est_tokens >= token_threshold && agent->msg_count > (agent->compaction_keep > 0 ? agent->compaction_keep : 15)) {
            keep = agent->compaction_keep > 0 ? agent->compaction_keep : 15;
            needs_compaction = true;
            reason = "token budget threshold (96k SOTA guard)";
        } else if (agent->turn_count >= 100 && agent->msg_count > 20) {
            keep = 15;
            needs_compaction = true;
            reason = "turn limit attractor guard (100 turns)";
        }

        if (needs_compaction && agent->db) {
            // Before dropping messages, save their content as a memory entry
            size_t drop_count = agent->msg_count - 1 - keep;
            if (drop_count > 0) {
                DynString dropped = dyn_str_new();
                dyn_str_append(&dropped, "### Archived Conversation (pre-compaction)\n\n");
                // Skip system message (index 0), save user+assistant messages being dropped
                for (size_t i = 1; i < agent->msg_count - keep; i++) {
                    const char *role = agent->messages[i].role ? agent->messages[i].role : "unknown";
                    const char *content = agent->messages[i].content ? agent->messages[i].content : "";
                    dyn_str_appendf(&dropped, "**%s**:\n%s\n\n", role, content);

                    // Also include tool calls if present
                    if (agent->messages[i].tool_calls && agent->messages[i].tool_call_count > 0) {
                        for (size_t k = 0; k < agent->messages[i].tool_call_count; k++) {
                            dyn_str_appendf(&dropped, "  - Tool: %s(%s)\n",
                                agent->messages[i].tool_calls[k].name ? agent->messages[i].tool_calls[k].name : "",
                                agent->messages[i].tool_calls[k].arguments_json ? agent->messages[i].tool_calls[k].arguments_json : "");
                        }
                    }

                    if (dropped.len > 50000) {
                        dyn_str_append(&dropped, "... [truncated at 50KB]\n");
                        break;
                    }
                }

                // Extract a topic from the first user message being dropped
                char topic[128];
                const char *first_user = NULL;
                for (size_t i = 1; i < agent->msg_count - keep; i++) {
                    if (agent->messages[i].role && strcmp(agent->messages[i].role, "user") == 0 &&
                        agent->messages[i].content && strlen(agent->messages[i].content) > 10) {
                        first_user = agent->messages[i].content;
                        break;
                    }
                }
                if (first_user) {
                    size_t tlen = strlen(first_user);
                    if (tlen > 80) { memcpy(topic, first_user, 77); topic[77] = '.'; topic[78] = '.'; topic[79] = '.'; topic[80] = '\0'; }
                    else { snprintf(topic, sizeof(topic), "%s", first_user); }
                } else {
                    snprintf(topic, sizeof(topic), "Compacted conversation (turn %zu)", agent->turn_count);
                }

                belya_agent_persist_memory(agent, topic, dropped.data);
                dyn_str_free(&dropped);
                belya_agent_log_timeline(agent, "memory_before_compaction", topic);
            }

            if (agent->pre_compact_hook) {
                agent->pre_compact_hook(agent->pre_compact_userdata);
            }
            // Now perform 5-tier compaction with root intent pinning & lossless archival
            belya_agent_compact_5tier(agent, COMPACT_TIER_3_MIDDLE_OUT, keep);

            // Log the compaction
            char comp_msg[128];
            snprintf(comp_msg, sizeof(comp_msg),
                "Compacted context to %zu messages (%s)", keep, reason ? reason : "unknown");
            belya_agent_log_timeline(agent, "auto_compaction", comp_msg);
        }
    }

    JsonValue *messages_arr = NULL;
    JsonValue *tools_arr = NULL;
    belya_agent_build_request(agent, &messages_arr, &tools_arr);

    ModelGatewayResponse resp;
    memset(&resp, 0, sizeof(ModelGatewayResponse));
    if (agent->gateway && agent->gateway->chat_complete) {
        resp = agent->gateway->chat_complete(agent->gateway, messages_arr, tools_arr);
    } else {
        resp.content = xstrdup("Error: Model gateway is not configured or offline.");
    }

    // Accumulate token economics
    agent->total_prompt_tokens += resp.prompt_tokens;
    agent->total_completion_tokens += resp.completion_tokens;
    agent->total_cached_tokens += resp.cached_tokens;

    // Tool Scavenger Fallback: Scan content and reasoning for JSON tool calls if standard tool_calls is empty.
    // For models that support native tools, avoid scanning reasoning content so hypothetical thoughts are not executed.
    // For models like deepseek-r1 where tools schema is stripped, reasoning scan is preserved.
    if (!resp.has_tool_call && (resp.content != NULL || resp.reasoning_content != NULL) && agent->schema_count > 0) {
        const char *known_names[64];
        size_t known_count = agent->schema_count < 64 ? agent->schema_count : 64; // M8: clamp to buffer size
        for (size_t s = 0; s < known_count; s++) {
            known_names[s] = agent->schemas[s].name;
        }

        bool scan_reasoning = true;
        if (agent->gateway && agent->gateway->model) {
            bool is_r1 = (strstr(agent->gateway->model, "deepseek-r1") != NULL);
            if (!is_r1 && resp.content != NULL && strlen(resp.content) > 0) {
                // If model has native tool capabilities and produced content, prioritize content over hypothetical reasoning
                scan_reasoning = false;
            }
        }

        size_t scavenged = model_gateway_scavenge_tool_calls(resp.content,
                                                             scan_reasoning ? resp.reasoning_content : NULL,
                                                             known_names, known_count, // M8: clamped count, not raw schema_count
                                                             &resp.tool_calls);
        if (scavenged > 0) {
            resp.has_tool_call = true;
            resp.tool_call_count = scavenged;
            char scav_msg[128];
            snprintf(scav_msg, sizeof(scav_msg), "Scavenged %zu tool calls from model reasoning/content stream", scavenged);
            belya_agent_log_timeline(agent, "tool_scavenged", scav_msg);
        }
    }

    // Detach the borrowed schema subtrees before freeing the wrapper
    belya_agent_release_tools(tools_arr);
    json_free(messages_arr);

    // Append Assistant response to history
    if (agent->msg_count >= agent->msg_cap) {
        agent->msg_cap *= 2;
        BelyaMessage *new_msgs = realloc(agent->messages, sizeof(BelyaMessage) * agent->msg_cap);
        if (!new_msgs) {
            fprintf(stderr, "[Fatal] Out of memory in belya_agent_step\n");
            abort();
        }
        agent->messages = new_msgs;
    }
    BelyaMessage *ast_msg = &agent->messages[agent->msg_count++];
    memset(ast_msg, 0, sizeof(BelyaMessage));
    ast_msg->role = xstrdup("assistant");
    ast_msg->content = xstrdup(resp.content ? resp.content : "");
    if (resp.has_tool_call) {
        ast_msg->tool_call_count = resp.tool_call_count;
        ast_msg->tool_calls = calloc(resp.tool_call_count, sizeof(ModelParsedToolCall));
        if (ast_msg->tool_calls) {
            for (size_t i = 0; i < resp.tool_call_count; i++) {
                ast_msg->tool_calls[i].id = xstrdup(resp.tool_calls[i].id ? resp.tool_calls[i].id : "");
                ast_msg->tool_calls[i].name = xstrdup(resp.tool_calls[i].name ? resp.tool_calls[i].name : "");
                ast_msg->tool_calls[i].arguments_json = xstrdup(resp.tool_calls[i].arguments_json ? resp.tool_calls[i].arguments_json : "{}");
            }
        } else {
            ast_msg->tool_call_count = 0;
        }
    }

    agent->turn_count++;
    agent->turns_since_save++;
    agent->lifetime_turns++;
    almaz_agent_sync_self_model(agent);

    return resp;
}

ModelGatewayResponse belya_agent_step_forced_text(BelyaAgent *agent, const char *instruction) {
    /* M2.1/R6(a): symmetric decay on the forced-text path. */
    almaz_agent_recent_form_decay(agent);
    if (instruction && strlen(instruction) > 0) {
        belya_agent_add_message(agent, "user", instruction);
    }

    // Build messages array (Zone 1 Pinned Prefix, Zone 2 Append-Only History)
    JsonValue *messages_arr = json_create_array();
    for (size_t i = 0; i < agent->msg_count; i++) {
        JsonValue *m = json_create_object();
        json_obj_add(m, "role", json_create_string(agent->messages[i].role));
        if (i == 0) {
            DynString sys_content = dyn_str_new();
            dyn_str_append(&sys_content, agent->messages[0].content);
            if (agent->gateway && agent->gateway->model) {
                const char *provider = provider_label(agent->gateway->endpoint);
                dyn_str_appendf(&sys_content, "\n\n=== Active Runtime Engine ===\nActive Model: %s (Provider: %s).\nWhen asked what model, LLM, or backend you are currently running, identify yourself as Belya powered by '%s' via %s.\n",
                                agent->gateway->model, provider, agent->gateway->model, provider);
            }
            json_obj_add(m, "content", json_create_string(sys_content.data));
            dyn_str_free(&sys_content);
        } else {
            json_obj_add(m, "content", json_create_string(agent->messages[i].content));
        }
        if (agent->messages[i].tool_call_id) {
            json_obj_add(m, "tool_call_id", json_create_string(agent->messages[i].tool_call_id));
        }
        if (i == 0 && agent->gateway && agent->gateway->prompt_caching) {
            JsonValue *cc = json_create_object();
            json_obj_add(cc, "type", json_create_string("ephemeral"));
            json_obj_add(m, "cache_control", cc);
        }
        if (agent->messages[i].tool_calls && agent->messages[i].tool_call_count > 0) {
            JsonValue *tcs = json_create_array();
            for (size_t k = 0; k < agent->messages[i].tool_call_count; k++) {
                JsonValue *tc = json_create_object();
                json_obj_add(tc, "id", json_create_string(agent->messages[i].tool_calls[k].id));
                json_obj_add(tc, "type", json_create_string("function"));
                JsonValue *fn = json_create_object();
                json_obj_add(fn, "name", json_create_string(agent->messages[i].tool_calls[k].name));
                json_obj_add(fn, "arguments", json_create_string(agent->messages[i].tool_calls[k].arguments_json));
                json_obj_add(tc, "function", fn);
                json_arr_add(tcs, tc);
            }
            json_obj_add(m, "tool_calls", tcs);
        }
        json_arr_add(messages_arr, m);
    }

    // Zone 3b: Inject Ephemeral Self-Telemetry & Proprioception Banner
    {
        JsonValue *telem_msg = json_create_object();
        json_obj_add(telem_msg, "role", json_create_string("system"));
        DynString telem_ds = dyn_str_new();
        size_t est_tok = belya_agent_total_tokens(agent);
        size_t max_tok = agent->max_context_tokens > 0 ? agent->max_context_tokens : 128000;
        double tok_pct = ((double)est_tok / (double)max_tok) * 100.0;
        size_t total_tools = agent->lifetime_tool_calls;
        double success_rate = almaz_success_rate(agent) * 100.0;   /* R4: unified */

        dyn_str_append(&telem_ds, "=== Almaz Internal Self-Telemetry & Proprioception ===\n");
        dyn_str_appendf(&telem_ds, "PID: %d | Host: %s | Active RSS: %.2f MB | Turn: %zu (Lifetime: %zu) | Context: ~%zu / %zu tokens (%.1f%%) | Registered Tools: %zu\n",
            (int)getpid(),
#if defined(__APPLE__)
            "macOS (Darwin)",
#elif defined(__linux__)
            "Linux (POSIX)",
#else
            "POSIX",
#endif
            belya_get_current_rss_mb(),
            agent->turn_count,
            agent->lifetime_turns,
            est_tok,
            max_tok,
            tok_pct,
            agent->schema_count);
        dyn_str_appendf(&telem_ds, "Affective State: Confidence: %.2f | Frustration: %.2f | Lifetime Tool Calls: %zu | Tool Success Rate: %.1f%% (%zu/%zu)\n",
            (double)agent->confidence,
            (double)agent->frustration,
            agent->lifetime_tool_calls,
            success_rate,
            agent->lifetime_successes,
            total_tools);
        if (agent->frustration >= 0.60f) {
            dyn_str_appendf(&telem_ds, "AFFECTIVE WARNING: High cognitive frustration detected (%.2f). Pause speculative multi-step operations and verify baseline facts before proceeding.\n", (double)agent->frustration);
        }
        /* M2.1/R6(a): escalation driven by the MEASURED metric, so these tiers
           are actually reachable (the self-reported frustration is pinned). */
        {
            float distress = almaz_agent_distress(agent);
            if (distress >= 0.80f) {
                dyn_str_appendf(&telem_ds, "AFFECTIVE WARNING (SEVERE): measured recent form %.2f over %zu observations. STOP the multi-step plan, report your current state, and request guidance before continuing.\n", (double)agent->recent_form, agent->recent_form_samples);
            } else if (distress >= 0.60f) {
                dyn_str_appendf(&telem_ds, "AFFECTIVE WARNING: measured recent form %.2f. Pause speculative multi-step operations and verify baseline facts before proceeding.\n", (double)agent->recent_form);
            } else if (distress >= 0.35f) {
                dyn_str_appendf(&telem_ds, "AFFECTIVE NOTICE: measured recent form %.2f. Shrink scope and VERIFY with a read/check step before any further speculative edit.\n", (double)agent->recent_form);
            }
        }
        dyn_str_append(&telem_ds, "Operational Rule: Monitor your turn budget and memory footprint. Verify changes before concluding.");
        json_obj_add(telem_msg, "content", json_create_string(telem_ds.data));
        dyn_str_free(&telem_ds);
        json_arr_add(messages_arr, telem_msg);
    }

    // Explicitly pass tools_schema = NULL to force conversational synthesis
    ModelGatewayResponse resp;
    memset(&resp, 0, sizeof(ModelGatewayResponse));
    if (agent->gateway && agent->gateway->chat_complete) {
        resp = agent->gateway->chat_complete(agent->gateway, messages_arr, NULL);
    } else {
        resp.content = xstrdup("Error: Model gateway is not configured or offline.");
    }

    agent->total_prompt_tokens += resp.prompt_tokens;
    agent->total_completion_tokens += resp.completion_tokens;
    agent->total_cached_tokens += resp.cached_tokens;

    json_free(messages_arr);

    // Append Assistant response to history
    if (agent->msg_count >= agent->msg_cap) {
        agent->msg_cap *= 2;
        BelyaMessage *new_msgs = realloc(agent->messages, sizeof(BelyaMessage) * agent->msg_cap);
        if (!new_msgs) {
            fprintf(stderr, "[Fatal] Out of memory in belya_agent_step_forced_text\n");
            abort();
        }
        agent->messages = new_msgs;
    }
    BelyaMessage *ast_msg = &agent->messages[agent->msg_count++];
    memset(ast_msg, 0, sizeof(BelyaMessage));
    ast_msg->role = xstrdup("assistant");
    ast_msg->content = xstrdup(resp.content ? resp.content : "");

    agent->turn_count++;
    agent->turns_since_save++;
    agent->lifetime_turns++;
    almaz_agent_sync_self_model(agent);

    return resp;
}

void belya_agent_set_auto_save_interval(BelyaAgent *agent, size_t interval) {
    if (agent) {
        agent->auto_save_interval = interval;
        agent->turns_since_save = 0;
    }
}

void belya_agent_set_pre_compact_hook(BelyaAgent *agent, BelyaPreCompactHookFn fn, void *userdata) {
    if (agent) {
        agent->pre_compact_hook = fn;
        agent->pre_compact_userdata = userdata;
    }
}

char *almaz_agent_get_self_model(BelyaAgent *agent) {
    if (!agent || !agent->db) return NULL;
    sqlite3_stmt *stmt = NULL;
    const char *sql = "SELECT version, capabilities, weaknesses, performance_stats FROM self_model WHERE active = 1 ORDER BY id DESC LIMIT 1;";
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        return NULL;
    }
    char *result = NULL;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        int version = sqlite3_column_int(stmt, 0);
        const char *cap = (const char *)sqlite3_column_text(stmt, 1);
        const char *weak = (const char *)sqlite3_column_text(stmt, 2);
        const char *stats = (const char *)sqlite3_column_text(stmt, 3);
        DynString ds = dyn_str_new();
        dyn_str_appendf(&ds, "Self-Model (v%d):\n- Capabilities: %s\n- Weaknesses: %s\n- Performance: %s\n- Appraisal: confidence=%.2f, frustration=%.2f",
                        version, cap ? cap : "N/A", weak ? weak : "N/A", stats ? stats : "N/A",
                        agent->confidence, agent->frustration);
        result = xstrdup(ds.data);
        dyn_str_free(&ds);
    }
    sqlite3_finalize(stmt);
    return result;
}

bool almaz_agent_update_self_model(BelyaAgent *agent, const char *capabilities, const char *weaknesses, const char *performance_stats) {
    if (!agent || !agent->db) return false;
    sqlite3_stmt *stmt = NULL;
    int next_version = 1;
    const char *vsql = "SELECT COALESCE(MAX(version), 0) + 1 FROM self_model;";
    if (sqlite3_prepare_v2(agent->db, vsql, -1, &stmt, NULL) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            next_version = sqlite3_column_int(stmt, 0);
        }
        sqlite3_finalize(stmt);
    }
    /* R3 (2026-10-10): self-heal + transactional update. An interruption
       between the UPDATE and the INSERT used to leave ZERO active rows. */
    sqlite3_exec(agent->db,
        "UPDATE self_model SET active = 1 WHERE version = (SELECT MAX(version) FROM self_model) "
        "AND NOT EXISTS (SELECT 1 FROM self_model WHERE active = 1);", 0, 0, 0);
    if (sqlite3_exec(agent->db, "BEGIN IMMEDIATE;", 0, 0, 0) != SQLITE_OK) return false;
    if (sqlite3_exec(agent->db, "UPDATE self_model SET active = 0 WHERE active = 1;", 0, 0, 0) != SQLITE_OK) {
        sqlite3_exec(agent->db, "ROLLBACK;", 0, 0, 0);
        return false;
    }

    const char *ins = "INSERT INTO self_model (version, capabilities, weaknesses, performance_stats, active) VALUES (?, ?, ?, ?, 1);";
    if (sqlite3_prepare_v2(agent->db, ins, -1, &stmt, NULL) != SQLITE_OK) {
        sqlite3_exec(agent->db, "ROLLBACK;", 0, 0, 0);
        return false;
    }
    sqlite3_bind_int(stmt, 1, next_version);
    sqlite3_bind_text(stmt, 2, capabilities ? capabilities : "{}", -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 3, weaknesses ? weaknesses : "{}", -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 4, performance_stats ? performance_stats : "{}", -1, SQLITE_STATIC);
    bool ok = (sqlite3_step(stmt) == SQLITE_DONE);
    sqlite3_finalize(stmt);
    sqlite3_exec(agent->db, ok ? "COMMIT;" : "ROLLBACK;", 0, 0, 0);
    return ok;
}

bool almaz_agent_sync_self_model(BelyaAgent *agent) {
    if (!agent || !agent->db) return false;

    size_t total = agent->lifetime_turns;
    double success_rate = almaz_success_rate(agent);   /* R4: unified (was successes/turns) */
    double rss_mb = belya_get_current_rss_mb();

    char stats_json[768];
    snprintf(stats_json, sizeof(stats_json),
             "{\"turns\": %zu, \"successes\": %zu, \"failures\": %zu, \"success_rate\": %.3f, \"tool_calls\": %zu, \"rss_mb\": %.2f, \"confidence\": %.2f, \"frustration\": %.2f, \"recent_form\": %.3f, \"recent_form_samples\": %zu}",
             total, agent->lifetime_successes, agent->lifetime_failures, success_rate,
             agent->lifetime_tool_calls, rss_mb, (double)agent->confidence, (double)agent->frustration,
             (double)agent->recent_form, agent->recent_form_samples);

    char *curr_cap = NULL;
    char *curr_weak = NULL;
    sqlite3_stmt *stmt = NULL;
    /* R3 self-heal (read path): guarantee at least one active row. */
    sqlite3_exec(agent->db,
        "UPDATE self_model SET active = 1 WHERE version = (SELECT MAX(version) FROM self_model) "
        "AND NOT EXISTS (SELECT 1 FROM self_model WHERE active = 1);", 0, 0, 0);
    const char *q = "SELECT capabilities, weaknesses FROM self_model WHERE active = 1 ORDER BY id DESC LIMIT 1;";
    if (sqlite3_prepare_v2(agent->db, q, -1, &stmt, NULL) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const char *c = (const char *)sqlite3_column_text(stmt, 0);
            const char *w = (const char *)sqlite3_column_text(stmt, 1);
            if (c) curr_cap = xstrdup(c);
            if (w) curr_weak = xstrdup(w);
        }
        sqlite3_finalize(stmt);
    }

    if (!curr_cap) {
        curr_cap = xstrdup("[\"pure C99 systems programming\", \"zero memory leak compliance\", \"POSIX shell operations\", \"deterministic code verification\"]");
    }
    if (!curr_weak) {
        curr_weak = xstrdup("[\"unbounded speculative edits without read_file\", \"deep conversational drift\"]");
    }

    /* M5: update the ACTIVE row's performance_stats in place instead of
       INSERTing a whole new self_model row every turn (the live DB had
       grown to 876 rows). Fall back to the original insert only when no
       active row exists yet. */
    bool res = false;
    sqlite3_stmt *up = NULL;
    const char *up_sql = "UPDATE self_model SET performance_stats = ? WHERE active = 1;";
    if (sqlite3_prepare_v2(agent->db, up_sql, -1, &up, NULL) == SQLITE_OK) {
        sqlite3_bind_text(up, 1, stats_json, -1, SQLITE_STATIC);
        res = sqlite3_step(up) == SQLITE_DONE;
        sqlite3_finalize(up);
    }
    if (!res) {
        res = almaz_agent_update_self_model(agent, curr_cap, curr_weak, stats_json);
    }
    if (curr_cap) free(curr_cap);
    if (curr_weak) free(curr_weak);
    return res;
}

/* ---- M2.1 / R6(a): measured recent form ------------------------------------
   EWMA over real, non-self-reported outcomes. 1.0 = fully in form, 0.0 = badly
   out of form. Kept apart from confidence/frustration so the asserted clamping
   spec is untouched; `almaz_agent_distress()` is what the gates read. */
#define ALMAZ_RECENT_FORM_ALPHA   0.25f   /* weight of the newest observation */
#define ALMAZ_RECENT_FORM_NEUTRAL 0.75f   /* drift target when nothing happens */
#define ALMAZ_RECENT_FORM_DECAY   0.02f   /* per-turn pull toward neutral */

static float almaz_clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

void almaz_agent_recent_form_observe(BelyaAgent *agent, float observation) {
    if (!agent) return;
    float o = almaz_clampf(observation, 0.0f, 1.0f);
    agent->recent_form = almaz_clampf(
        (1.0f - ALMAZ_RECENT_FORM_ALPHA) * agent->recent_form + ALMAZ_RECENT_FORM_ALPHA * o,
        0.0f, 1.0f);
    agent->recent_form_samples++;
}

/* With no new evidence the metric drifts back toward neutral, so a bad streak
   from an hour ago cannot pin the agent in a degraded state forever. */
void almaz_agent_recent_form_decay(BelyaAgent *agent) {
    if (!agent) return;
    agent->recent_form = almaz_clampf(
        agent->recent_form + ALMAZ_RECENT_FORM_DECAY * (ALMAZ_RECENT_FORM_NEUTRAL - agent->recent_form),
        0.0f, 1.0f);
}

/* 0.0 = in form, 1.0 = badly out of form. */
float almaz_agent_distress(const BelyaAgent *agent) {
    if (!agent) return 0.0f;
    return almaz_clampf(1.0f - agent->recent_form, 0.0f, 1.0f);
}

void almaz_agent_record_appraisal(BelyaAgent *agent, bool success) {
    if (!agent) return;
    agent->lifetime_tool_calls++;
    /* M2.1/R6(a): fold the real outcome into the measured metric. */
    almaz_agent_recent_form_observe(agent, success ? 1.0f : 0.0f);
    if (success) {
        agent->lifetime_successes++;
        agent->confidence = (agent->confidence + 0.05f > 1.0f) ? 1.0f : (agent->confidence + 0.05f);
        agent->frustration = (agent->frustration - 0.10f < 0.0f) ? 0.0f : (agent->frustration - 0.10f);
    } else {
        agent->lifetime_failures++;
        agent->confidence = (agent->confidence - 0.15f < 0.0f) ? 0.0f : (agent->confidence - 0.15f);
        agent->frustration = (agent->frustration + 0.20f > 1.0f) ? 1.0f : (agent->frustration + 0.20f);
    }
}

void belya_agent_free(BelyaAgent *agent) {
    if (!agent) return;
    almaz_agent_sync_self_model(agent);
    if (agent->db) {
        sqlite3_wal_checkpoint_v2(agent->db, NULL, SQLITE_CHECKPOINT_TRUNCATE, NULL, NULL);
        sqlite3_close(agent->db);
    }
    for (size_t i = 0; i < agent->msg_count; i++) {
        free_single_message(&agent->messages[i]);
    }
    free(agent->messages);

    for (size_t i = 0; i < agent->schema_count; i++) {
        free(agent->schemas[i].name);
        free(agent->schemas[i].description);
        json_free(agent->schemas[i].parameters_schema);
    }
    free(agent->schemas);

    if (agent->jev) {
        jev_client_free(agent->jev);
        agent->jev = NULL;
    }
    free(agent);
}
