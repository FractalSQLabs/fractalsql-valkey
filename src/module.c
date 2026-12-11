/* src/module.c
 * fractalsql-valkey: FractalSQL as a Valkey module.
 * SPDX-License-Identifier: Apache-2.0 AND BSD-2-Clause
 * SPDX-FileCopyrightText: 2014 Hamid Salimi (SFS algorithmic lineage)
 * SPDX-FileCopyrightText: 2026 Daniel Gardiner d/b/a FractalSQLabs
 *
 * Stable ABI target: Valkey 7.2+ (REDISMODULE_APIVER_1, which 8.x keeps).
 *
 * Commands (see the per-file headers for the argument lists):
 *   fv_search.c     FRACTAL.SEARCH, FRACTAL.EXPLORE
 *   fv_index.c      FRACTAL.INDEX.CREATE, FRACTAL.INDEX.REBUILD, FRACTAL.INDEX.REFRESH, FRACTAL.INDEX.DROP, FRACTAL.INDEX.INFO, FRACTAL.INDEX.LIST
 *   fv_vector.c     FRACTAL.VECTOR.*
 *   fv_analytics.c  FRACTAL.DIM.*, FRACTAL.SERIES.*, FRACTAL.CYCLE.DETECT,
 *                   FRACTAL.TDA.PERSISTENCE, FRACTAL.OPTIMIZE.PORTFOLIO,
 *                   FRACTAL.MORPH.*
 *   fv_daemon.c     FRACTAL.REASON, FRACTAL.EMBED, FRACTAL.LEDGER.*,
 *                   FRACTAL.AUDIT.*  (through the fractalsqld daemon)
 *   (here)          FRACTAL.EDITION, FRACTAL.VERSION
 *
 * Load-time arguments:
 *   loadmodule fractalsql.so [threads N] [max-inflight-mb M]
 *     threads          worker threads for long-running commands (default 4, 1..64)
 *     max-inflight-mb  cap on decoded input held by running jobs (default 1024,
 *                      0 = unlimited); requests over it are refused, not queued
 *     daemon-socket / daemon-key-file   the fractalsqld daemon (both or neither;
 *                      the key file must be mode 0600). Without them the
 *                      reasoning, embedding and ledger commands answer with
 *                      a "not configured" error and everything else works
 *     daemon-timeout-s per-call daemon timeout (default 60, 1..3600)
 *     agent-partial-reasoning-fail yes|no  search_agent / rag_agent: on a reasoning failure
 *                      return the retrieval plus "reasoning_step_failed" instead of an
 *                      error (default no)
 *     auto-execute on|off  whether FRACTAL.AGENT.DATA_ANALYST may run the query the
 *                      model writes when a caller asks with AUTO_EXECUTE yes
 *                      (default on; off refuses the request)
 *
 * The statically linked core archive is the sovereign community build.
 */


#include "fv_common.h"

#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <strings.h>

#define MODULE_NAME      "fractalsql"
#define MODULE_VERSION   1
#define EDITION_STRING   "Community"
#define VERSION_STRING   FRACTALSQL_VERSION

/* The work limits, if the host sets them. The engine holds them process-wide and reads them
 * without a lock, so they are set once, when this module loads, and every client of the
 * server shares the result. A value the engine refuses (not a number, or past the ceiling)
 * leaves the default in place; 0 restores the default. */
void
fv_apply_work_limits(void)
{
    static const struct { const char *env; fsql_limit_t which; } limits[] = {
        { "FRACTALSQL_SEARCH_WORK_LIMIT", FSQL_LIMIT_SEARCH_WORK },
        { "FRACTALSQL_SUBSET_WORK_LIMIT", FSQL_LIMIT_SUBSET_WORK },
        { "FRACTALSQL_PERIODOGRAM_SAMPLES_LIMIT", FSQL_LIMIT_PERIODOGRAM_SAMPLES },
        { "FRACTALSQL_FINGERPRINT_WORK_LIMIT", FSQL_LIMIT_FINGERPRINT_WORK },
        { "FRACTALSQL_GEOMETRY_WORK_LIMIT", FSQL_LIMIT_GEOMETRY_WORK },
    };
    size_t i;
    for (i = 0; i < sizeof limits / sizeof limits[0]; i++) {
        const char *v = getenv(limits[i].env);
        char *end = NULL;
        unsigned long long n;
        if (v == NULL || *v == '\0') continue;
        n = strtoull(v, &end, 10);
        if (end == v || *end != '\0' || fsql_limit_set(limits[i].which, (uint64_t)n) != FSQL_OK) {
            fprintf(stderr, "fractalsql: %s is not a value the engine accepts; the default limit stands\n",
                    limits[i].env);
        }
    }

    /* What is in force, so the host's log records it: the module runs inside the
       database server's process, which keeps no ledger of its own. */
    {
        static const struct { const char *name; fsql_limit_t which; } in_force[] = {
            { "search work", FSQL_LIMIT_SEARCH_WORK },
            { "subset work", FSQL_LIMIT_SUBSET_WORK },
            { "periodogram samples", FSQL_LIMIT_PERIODOGRAM_SAMPLES },
            { "fingerprint work", FSQL_LIMIT_FINGERPRINT_WORK },
            { "geometry work", FSQL_LIMIT_GEOMETRY_WORK },
        };
        size_t i;
        fprintf(stderr, "fractalsql: work limits in force:");
        for (i = 0; i < sizeof in_force / sizeof in_force[0]; i++) {
            uint64_t v = 0;
            if (fsql_limit_get(in_force[i].which, &v, NULL, NULL) == FSQL_OK) {
                fprintf(stderr, " %s %llu", in_force[i].name, (unsigned long long)v);
            }
        }
        fprintf(stderr, "\n");
    }

    /* The record of a limit that is not the default, for the daemon's ledger. The module
       loads before the daemon may be up, so the record waits for a call that reaches it. */
    {
        static const struct { const char *name; fsql_limit_t which; } changed[] = {
            { "search_work", FSQL_LIMIT_SEARCH_WORK },
            { "subset_work", FSQL_LIMIT_SUBSET_WORK },
            { "periodogram_samples", FSQL_LIMIT_PERIODOGRAM_SAMPLES },
            { "fingerprint_work", FSQL_LIMIT_FINGERPRINT_WORK },
            { "geometry_work", FSQL_LIMIT_GEOMETRY_WORK },
        };
        size_t i;
        for (i = 0; i < sizeof changed / sizeof changed[0]; i++) {
            uint64_t value = 0, dflt = 0, ceiling = 0;
            if (fsql_limit_get(changed[i].which, &value, &dflt, &ceiling) != FSQL_OK) continue;
            if (value == dflt) continue;
            char json[256];
            int n = snprintf(json, sizeof json,
                    "{\"limit\":\"%s\",\"value\":%llu,\"default\":%llu,\"ceiling\":%llu}",
                    changed[i].name, (unsigned long long)value, (unsigned long long)dflt,
                    (unsigned long long)ceiling);
            if (n > 0 && (size_t) n < sizeof json) {
                fv_daemon_audit_limits(json, (size_t) n);
            }
        }
    }
}

static int
Edition_Command(RedisModuleCtx *ctx, RedisModuleString **argv, int argc)
{
    (void) argv;
    if (argc != 1) return RedisModule_WrongArity(ctx);
    return RedisModule_ReplyWithSimpleString(ctx, EDITION_STRING);
}

static int
Version_Command(RedisModuleCtx *ctx, RedisModuleString **argv, int argc)
{
    (void) argv;
    if (argc != 1) return RedisModule_WrongArity(ctx);
    return RedisModule_ReplyWithSimpleString(ctx, VERSION_STRING);
}

static int
parse_int_arg(RedisModuleString *s, long long lo, long long hi, long long *out)
{
    long long v;
    if (RedisModule_StringToLongLong(s, &v) != REDISMODULE_OK || v < lo || v > hi) return -1;
    *out = v;
    return 0;
}

int
RedisModule_OnLoad(RedisModuleCtx *ctx, RedisModuleString **argv, int argc)
{
    if (RedisModule_Init(ctx, MODULE_NAME, MODULE_VERSION, REDISMODULE_APIVER_1) == REDISMODULE_ERR)
        return REDISMODULE_ERR;

    fv_apply_work_limits();

    long long threads = 4, inflight_mb = 1024, daemon_timeout = 60, max_sessions = 64, session_ttl = 3600;
    int agent_partial = 0, agent_use_index = 0, auto_execute = 1;
    long long agent_index_min_rows = 10000;
    char daemon_sock[256] = "", daemon_key[512] = "";
    for (int i = 0; i < argc; i += 2) {
        size_t l;
        const char *k = RedisModule_StringPtrLen(argv[i], &l);
        if (i + 1 >= argc) {
            RedisModule_Log(ctx, "warning", "fractalsql: option '%.32s' needs a value", k);
            return REDISMODULE_ERR;
        }
        if (l == 7 && strncasecmp(k, "threads", 7) == 0) {
            if (parse_int_arg(argv[i + 1], 1, 64, &threads) != 0) {
                RedisModule_Log(ctx, "warning", "fractalsql: threads must be an integer in [1, 64]");
                return REDISMODULE_ERR;
            }
        } else if (l == 15 && strncasecmp(k, "max-inflight-mb", 15) == 0) {
            if (parse_int_arg(argv[i + 1], 0, 1 << 20, &inflight_mb) != 0) {
                RedisModule_Log(ctx, "warning", "fractalsql: max-inflight-mb must be an integer in [0, 1048576]");
                return REDISMODULE_ERR;
            }
        } else if (l == 12 && strncasecmp(k, "max-sessions", 12) == 0) {
            if (parse_int_arg(argv[i + 1], 1, 4096, &max_sessions) != 0) {
                RedisModule_Log(ctx, "warning", "fractalsql: max-sessions must be an integer in [1, 4096]");
                return REDISMODULE_ERR;
            }
        } else if (l == 15 && strncasecmp(k, "session-ttl-sec", 15) == 0) {
            if (parse_int_arg(argv[i + 1], 0, 86400 * 30, &session_ttl) != 0) {
                RedisModule_Log(ctx, "warning", "fractalsql: session-ttl-sec must be an integer in [0, 2592000] (0 = never expire)");
                return REDISMODULE_ERR;
            }
        } else if (l == 13 && strncasecmp(k, "daemon-socket", 13) == 0) {
            size_t vl; const char *v = RedisModule_StringPtrLen(argv[i + 1], &vl);
            if (vl == 0 || vl >= sizeof daemon_sock) {
                RedisModule_Log(ctx, "warning", "fractalsql: daemon-socket is empty or too long");
                return REDISMODULE_ERR;
            }
            memcpy(daemon_sock, v, vl); daemon_sock[vl] = '\0';
        } else if (l == 15 && strncasecmp(k, "daemon-key-file", 15) == 0) {
            size_t vl; const char *v = RedisModule_StringPtrLen(argv[i + 1], &vl);
            if (vl == 0 || vl >= sizeof daemon_key) {
                RedisModule_Log(ctx, "warning", "fractalsql: daemon-key-file is empty or too long");
                return REDISMODULE_ERR;
            }
            memcpy(daemon_key, v, vl); daemon_key[vl] = '\0';
        } else if (l == 16 && strncasecmp(k, "daemon-timeout-s", 16) == 0) {
            if (parse_int_arg(argv[i + 1], 1, 3600, &daemon_timeout) != 0) {
                RedisModule_Log(ctx, "warning", "fractalsql: daemon-timeout-s must be an integer in [1, 3600]");
                return REDISMODULE_ERR;
            }
        } else if (l == 28 && strncasecmp(k, "agent-partial-reasoning-fail", 28) == 0) {
            size_t vl; const char *v = RedisModule_StringPtrLen(argv[i + 1], &vl);
            if (vl == 3 && strncasecmp(v, "yes", 3) == 0) agent_partial = 1;
            else if (vl == 2 && strncasecmp(v, "no", 2) == 0) agent_partial = 0;
            else {
                RedisModule_Log(ctx, "warning", "fractalsql: agent-partial-reasoning-fail must be yes or no");
                return REDISMODULE_ERR;
            }
        } else if (l == 12 && strncasecmp(k, "auto-execute", 12) == 0) {
            size_t vl; const char *v = RedisModule_StringPtrLen(argv[i + 1], &vl);
            if (vl == 2 && strncasecmp(v, "on", 2) == 0) auto_execute = 1;
            else if (vl == 3 && strncasecmp(v, "off", 3) == 0) auto_execute = 0;
            else {
                RedisModule_Log(ctx, "warning", "fractalsql: auto-execute must be on or off");
                return REDISMODULE_ERR;
            }
        } else if (l == 15 && strncasecmp(k, "agent-use-index", 15) == 0) {
            size_t vl; const char *v = RedisModule_StringPtrLen(argv[i + 1], &vl);
            if (vl == 3 && strncasecmp(v, "yes", 3) == 0) agent_use_index = 1;
            else if (vl == 2 && strncasecmp(v, "no", 2) == 0) agent_use_index = 0;
            else if (vl == 4 && strncasecmp(v, "auto", 4) == 0) agent_use_index = 2;
            else {
                RedisModule_Log(ctx, "warning", "fractalsql: agent-use-index must be yes, no or auto");
                return REDISMODULE_ERR;
            }
        } else if (l == 20 && strncasecmp(k, "agent-index-min-rows", 20) == 0) {
            if (parse_int_arg(argv[i + 1], 0, 2000000, &agent_index_min_rows) != 0) {
                RedisModule_Log(ctx, "warning", "fractalsql: agent-index-min-rows must be an integer in [0, 2000000]");
                return REDISMODULE_ERR;
            }
        } else {
            RedisModule_Log(ctx, "warning", "fractalsql: unknown option '%.32s'", k);
            return REDISMODULE_ERR;
        }
    }

    /* The daemon is optional, but its two settings come as a pair. */
    if ((daemon_sock[0] != '\0') != (daemon_key[0] != '\0')) {
        RedisModule_Log(ctx, "warning", "fractalsql: daemon-socket and daemon-key-file must be given together");
        return REDISMODULE_ERR;
    }
    if (daemon_sock[0] != '\0') {
        char derr[256];
        if (fv_daemon_configure(daemon_sock, daemon_key, (unsigned) daemon_timeout, derr, sizeof derr) != 0) {
            RedisModule_Log(ctx, "warning", "fractalsql: %s", derr);
            return REDISMODULE_ERR;
        }
    }

    fv_agents_configure(agent_partial, agent_use_index, (int) agent_index_min_rows, auto_execute);
    fv_session_configure((int) max_sessions, (int) session_ttl);
    if (fv_pool_start((int) threads, (size_t) inflight_mb * 1024u * 1024u) != 0) {
        RedisModule_Log(ctx, "warning", "fractalsql: could not start the worker pool");
        return REDISMODULE_ERR;
    }

    if (fv_register_search(ctx) == REDISMODULE_ERR ||
        fv_register_vector(ctx) == REDISMODULE_ERR ||
        fv_register_analytics(ctx) == REDISMODULE_ERR ||
        fv_register_daemon(ctx) == REDISMODULE_ERR ||
        fv_register_agents(ctx) == REDISMODULE_ERR ||
        fv_register_session(ctx) == REDISMODULE_ERR ||
        fv_register_index(ctx) == REDISMODULE_ERR ||
        fv_register_feature(ctx) == REDISMODULE_ERR ||
#ifdef FV_OOM_INJECT
        fv_register_oom(ctx) == REDISMODULE_ERR ||
#endif
        RedisModule_CreateCommand(ctx, "fractal.edition", Edition_Command, "readonly fast", 0, 0, 0) == REDISMODULE_ERR ||
        RedisModule_CreateCommand(ctx, "fractal.version", Version_Command, "readonly fast", 0, 0, 0) == REDISMODULE_ERR ||
        fv_acl(ctx, "fractal.edition", "read fast") != 0 ||
        fv_acl(ctx, "fractal.version", "read fast") != 0) {
        fv_pool_stop();
        return REDISMODULE_ERR;
    }
    return REDISMODULE_OK;
}

/* MODULE UNLOAD: refuse while any job is queued, running, or awaiting its
 * reply; otherwise stop the workers (which frees their core contexts) and
 * free the main thread's. */
int
RedisModule_OnUnload(RedisModuleCtx *ctx)
{
    (void) ctx;
    if (fv_pool_stop() != 0) return REDISMODULE_ERR;
    fv_session_shutdown();
    fv_thread_ctx_free();
    return REDISMODULE_OK;
}
