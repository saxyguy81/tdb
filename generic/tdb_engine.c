#include <tcl.h>
#include <string.h>
#include <stdlib.h>

#ifndef TCL_ALLOW_INLINE_COMPILATION
#define TCL_ALLOW_INLINE_COMPILATION 0
#endif

#define TDB_GLOBAL_VAR_STOPPED "::tdb::_stopped"
#define TDB_GLOBAL_VAR_LAST_STOP "::tdb::_last_stop"
#define TDB_GLOBAL_VAR_RESUME "::tdb::_resume"

/* ----------------------------------------------------------------------
 * State and breakpoint records
 * ---------------------------------------------------------------------- */

typedef enum {
    TDB_BP_NONE = 0,
    TDB_BP_FILE,
    TDB_BP_PROC,
    TDB_BP_METHOD
} TdbBreakpointType;

typedef struct TdbBreakpoint {
    int id;
    TdbBreakpointType type;
    Tcl_Obj *filePath;      /* normalized path */
    int line;               /* for file breakpoints */
    Tcl_Obj *procName;      /* ::qualified name */
    Tcl_Obj *methodPattern; /* object glob */
    Tcl_Obj *methodName;    /* method */
    Tcl_Obj *condition;     /* step 5 */
    Tcl_Obj *hitCountSpec;  /* step 5 */
    int oneshot;            /* step 5 */
    Tcl_Obj *logMessage;    /* step 5 */
} TdbBreakpoint;

typedef struct {
    Tcl_Interp *interp;
    int started;
    int perfAllowInline;
    int pathNormalize;

    Tcl_HashTable breakpoints; /* key: (void*)(intptr_t)id -> TdbBreakpoint* */
    int nextBreakpointId;
    int fileBreakpointCount;
    int procBreakpointCount;
    int methodBreakpointCount;

    int isPaused;            /* re-entrancy guard for future trace */
    Tcl_Obj *lastStopDict;   /* refcounted */
} TdbState;

/* ----------------------------------------------------------------------
 * Utilities
 * ---------------------------------------------------------------------- */

static int
TdbError(Tcl_Interp *interp, const char *subsystem, const char *detail, const char *message)
{
    Tcl_SetObjResult(interp, Tcl_NewStringObj(message, -1));
    if (detail) {
        Tcl_SetErrorCode(interp, "TDB", subsystem, detail, NULL);
    } else {
        Tcl_SetErrorCode(interp, "TDB", subsystem, NULL);
    }
    return TCL_ERROR;
}

static void TdbStateCleanup(ClientData clientData, Tcl_Interp *interp);

static TdbState *
TdbGetState(Tcl_Interp *interp)
{
    TdbState *state = (TdbState *)Tcl_GetAssocData(interp, "tdb::state", NULL);
    if (state) return state;
    state = (TdbState *)ckalloc(sizeof(TdbState));
    memset(state, 0, sizeof(TdbState));
    state->interp = interp;
    state->perfAllowInline = 1;
    state->pathNormalize = 1;
    state->nextBreakpointId = 1;
    Tcl_InitHashTable(&state->breakpoints, TCL_ONE_WORD_KEYS);
    Tcl_SetAssocData(interp, "tdb::state", TdbStateCleanup, state);
    return state;
}

static void
TdbAdjustCounts(TdbState *state, TdbBreakpointType type, int delta)
{
    if (type == TDB_BP_FILE) state->fileBreakpointCount += delta;
    else if (type == TDB_BP_PROC) state->procBreakpointCount += delta;
    else if (type == TDB_BP_METHOD) state->methodBreakpointCount += delta;
    if (state->fileBreakpointCount < 0) state->fileBreakpointCount = 0;
    if (state->procBreakpointCount < 0) state->procBreakpointCount = 0;
    if (state->methodBreakpointCount < 0) state->methodBreakpointCount = 0;
}

static void
TdbBreakpointFree(TdbBreakpoint *bp)
{
    if (!bp) return;
    if (bp->filePath) Tcl_DecrRefCount(bp->filePath);
    if (bp->procName) Tcl_DecrRefCount(bp->procName);
    if (bp->methodPattern) Tcl_DecrRefCount(bp->methodPattern);
    if (bp->methodName) Tcl_DecrRefCount(bp->methodName);
    if (bp->condition) Tcl_DecrRefCount(bp->condition);
    if (bp->hitCountSpec) Tcl_DecrRefCount(bp->hitCountSpec);
    if (bp->logMessage) Tcl_DecrRefCount(bp->logMessage);
    ckfree(bp);
}

static void
TdbRemoveBreakpointEntry(TdbState *state, Tcl_HashEntry *entry)
{
    if (!entry) return;
    TdbBreakpoint *bp = (TdbBreakpoint *)Tcl_GetHashValue(entry);
    if (bp) TdbAdjustCounts(state, bp->type, -1);
    TdbBreakpointFree(bp);
    Tcl_DeleteHashEntry(entry);
}

static void
TdbBreakpointClearAll(TdbState *state)
{
    Tcl_HashSearch search;
    Tcl_HashEntry *entry = Tcl_FirstHashEntry(&state->breakpoints, &search);
    while (entry) {
        Tcl_HashEntry *next = Tcl_NextHashEntry(&search);
        TdbRemoveBreakpointEntry(state, entry);
        entry = next;
    }
    state->nextBreakpointId = 1;
    state->fileBreakpointCount = 0;
    state->procBreakpointCount = 0;
    state->methodBreakpointCount = 0;
}

static void
TdbStateCleanup(ClientData clientData, Tcl_Interp *interp)
{
    (void)interp;
    TdbState *state = (TdbState *)clientData;
    if (!state) return;
    TdbBreakpointClearAll(state);
    Tcl_DeleteHashTable(&state->breakpoints);
    if (state->lastStopDict) Tcl_DecrRefCount(state->lastStopDict);
    ckfree(state);
}

static Tcl_Obj *
TdbMaybeNormalizePath(TdbState *state, Tcl_Obj *pathObj)
{
    Tcl_Obj *result = pathObj;
    if (state->pathNormalize) {
        Tcl_Obj *norm = Tcl_FSGetNormalizedPath(state->interp, pathObj);
        if (norm) result = norm;
    }
    Tcl_IncrRefCount(result);
    return result;
}

static Tcl_Obj *
TdbBreakpointToDict(Tcl_Interp *interp, const TdbBreakpoint *bp)
{
    Tcl_Obj *dict = Tcl_NewDictObj();
    Tcl_DictObjPut(interp, dict, Tcl_NewStringObj("id", -1), Tcl_NewIntObj(bp->id));
    const char *typeStr = "unknown";
    switch (bp->type) {
        case TDB_BP_FILE: typeStr = "file"; break;
        case TDB_BP_PROC: typeStr = "proc"; break;
        case TDB_BP_METHOD: typeStr = "method"; break;
        default: break;
    }
    Tcl_DictObjPut(interp, dict, Tcl_NewStringObj("type", -1), Tcl_NewStringObj(typeStr, -1));
    if (bp->filePath) {
        Tcl_DictObjPut(interp, dict, Tcl_NewStringObj("file", -1), bp->filePath);
        Tcl_IncrRefCount(bp->filePath); Tcl_DecrRefCount(bp->filePath);
    }
    if (bp->line > 0) {
        Tcl_DictObjPut(interp, dict, Tcl_NewStringObj("line", -1), Tcl_NewIntObj(bp->line));
    }
    if (bp->procName) {
        Tcl_DictObjPut(interp, dict, Tcl_NewStringObj("proc", -1), bp->procName);
        Tcl_IncrRefCount(bp->procName); Tcl_DecrRefCount(bp->procName);
    }
    if (bp->methodPattern) {
        Tcl_DictObjPut(interp, dict, Tcl_NewStringObj("pattern", -1), bp->methodPattern);
        Tcl_IncrRefCount(bp->methodPattern); Tcl_DecrRefCount(bp->methodPattern);
    }
    if (bp->methodName) {
        Tcl_DictObjPut(interp, dict, Tcl_NewStringObj("method", -1), bp->methodName);
        Tcl_IncrRefCount(bp->methodName); Tcl_DecrRefCount(bp->methodName);
    }
    if (bp->condition) {
        Tcl_DictObjPut(interp, dict, Tcl_NewStringObj("condition", -1), bp->condition);
        Tcl_IncrRefCount(bp->condition); Tcl_DecrRefCount(bp->condition);
    }
    if (bp->hitCountSpec) {
        Tcl_DictObjPut(interp, dict, Tcl_NewStringObj("hitCount", -1), bp->hitCountSpec);
        Tcl_IncrRefCount(bp->hitCountSpec); Tcl_DecrRefCount(bp->hitCountSpec);
    }
    if (bp->logMessage) {
        Tcl_DictObjPut(interp, dict, Tcl_NewStringObj("log", -1), bp->logMessage);
        Tcl_IncrRefCount(bp->logMessage); Tcl_DecrRefCount(bp->logMessage);
    }
    Tcl_DictObjPut(interp, dict, Tcl_NewStringObj("oneshot", -1), Tcl_NewBooleanObj(bp->oneshot));
    return dict;
}

/* ----------------------------------------------------------------------
 * Pause/resume plumbing
 * ---------------------------------------------------------------------- */

static void
Tdb_SetStopEvent(Tcl_Interp *interp, Tcl_Obj *eventDict)
{
    TdbState *state = TdbGetState(interp);
    Tcl_IncrRefCount(eventDict);
    if (state->lastStopDict) Tcl_DecrRefCount(state->lastStopDict);
    state->lastStopDict = eventDict;

    /* publish to globals */
    Tcl_IncrRefCount(eventDict);
    Tcl_SetVar2Ex(interp, TDB_GLOBAL_VAR_STOPPED, NULL, eventDict, TCL_GLOBAL_ONLY);
    Tcl_DecrRefCount(eventDict);

    Tcl_IncrRefCount(eventDict);
    Tcl_SetVar2Ex(interp, TDB_GLOBAL_VAR_LAST_STOP, NULL, eventDict, TCL_GLOBAL_ONLY);
    Tcl_DecrRefCount(eventDict);
}

static void
Tdb_EnterPauseLoop(Tcl_Interp *interp)
{
    TdbState *state = TdbGetState(interp);
    if (state->isPaused) return; /* re-entrancy guard */
    state->isPaused = 1;
    if (Tcl_EvalEx(interp, "vwait ::tdb::_resume", -1, TCL_EVAL_GLOBAL) != TCL_OK) {
        Tcl_BackgroundError(interp);
    }
    Tcl_UnsetVar(interp, TDB_GLOBAL_VAR_RESUME, TCL_GLOBAL_ONLY);
    state->isPaused = 0;
}

/* ----------------------------------------------------------------------
 * Commands: config, start/stop, breakpoint API, _pauseNow
 * ---------------------------------------------------------------------- */

static int
TdbConfigExport(TdbState *state, Tcl_Interp *interp)
{
    Tcl_Obj *dict = Tcl_NewDictObj();
    Tcl_DictObjPut(interp, dict, Tcl_NewStringObj("-perf.allowInline", -1), Tcl_NewIntObj(state->perfAllowInline));
    Tcl_DictObjPut(interp, dict, Tcl_NewStringObj("-path.normalize", -1), Tcl_NewIntObj(state->pathNormalize));
    Tcl_SetObjResult(interp, dict);
    return TCL_OK;
}

static int
TdbConfigCmd(ClientData cd, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
    (void)cd;
    TdbState *state = TdbGetState(interp);
    if (objc == 1) return TdbConfigExport(state, interp);
    if (((objc - 1) % 2) != 0) {
        Tcl_WrongNumArgs(interp, 1, objv, "?-option value ...?");
        Tcl_SetErrorCode(interp, "TDB", "CONFIG", "USAGE", NULL);
        return TCL_ERROR;
    }
    for (int i = 1; i < objc; i += 2) {
        const char *opt = Tcl_GetString(objv[i]);
        int b;
        if (strcmp(opt, "-perf.allowInline") == 0) {
            if (Tcl_GetBooleanFromObj(interp, objv[i+1], &b) != TCL_OK) {
                Tcl_SetErrorCode(interp, "TDB", "CONFIG", "VALUE", NULL);
                return TCL_ERROR;
            }
            state->perfAllowInline = b ? 1 : 0;
        } else if (strcmp(opt, "-path.normalize") == 0) {
            if (Tcl_GetBooleanFromObj(interp, objv[i+1], &b) != TCL_OK) {
                Tcl_SetErrorCode(interp, "TDB", "CONFIG", "VALUE", NULL);
                return TCL_ERROR;
            }
            state->pathNormalize = b ? 1 : 0;
        } else {
            return TdbError(interp, "CONFIG", "OPTION", "unknown configuration option");
        }
    }
    return TdbConfigExport(state, interp);
}

static int
TdbStartCmd(ClientData cd, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
    (void)cd;
    if (objc != 1) {
        Tcl_WrongNumArgs(interp, 1, objv, NULL);
        Tcl_SetErrorCode(interp, "TDB", "START", "USAGE", NULL);
        return TCL_ERROR;
    }
    TdbState *state = TdbGetState(interp);
    state->started = 1;
    Tcl_ResetResult(interp);
    return TCL_OK;
}

static int
TdbStopCmd(ClientData cd, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
    (void)cd;
    if (objc != 1) {
        Tcl_WrongNumArgs(interp, 1, objv, NULL);
        Tcl_SetErrorCode(interp, "TDB", "STOP", "USAGE", NULL);
        return TCL_ERROR;
    }
    TdbState *state = TdbGetState(interp);
    state->started = 0;
    state->isPaused = 0;
    /* clear breakpoints and pause state */
    TdbBreakpointClearAll(state);
    if (state->lastStopDict) { Tcl_DecrRefCount(state->lastStopDict); state->lastStopDict = NULL; }
    Tcl_UnsetVar(interp, TDB_GLOBAL_VAR_RESUME, TCL_GLOBAL_ONLY);
    Tcl_ResetResult(interp);
    return TCL_OK;
}

static int
TdbBreakAddCmd(TdbState *state, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
    if (objc < 4) {
        Tcl_WrongNumArgs(interp, 2, objv, "-file|-proc|-method ...");
        Tcl_SetErrorCode(interp, "TDB", "BREAK", "USAGE", NULL);
        return TCL_ERROR;
    }
    TdbBreakpointType type = TDB_BP_NONE;
    Tcl_Obj *fileObj = NULL, *procName = NULL, *methodPattern = NULL, *methodName = NULL;
    int line = -1;
    for (int i=2;i<objc;i++) {
        const char *opt = Tcl_GetString(objv[i]);
        if (strcmp(opt, "-file") == 0) {
            if (++i >= objc) return TdbError(interp, "BREAK", "USAGE", "missing value for -file");
            if (type != TDB_BP_NONE && type != TDB_BP_FILE) return TdbError(interp, "BREAK", "TARGET", "conflicting breakpoint target options");
            type = TDB_BP_FILE; fileObj = objv[i];
        } else if (strcmp(opt, "-line") == 0) {
            if (++i >= objc) return TdbError(interp, "BREAK", "USAGE", "missing value for -line");
            if (Tcl_GetIntFromObj(interp, objv[i], &line) != TCL_OK) { Tcl_SetErrorCode(interp, "TDB","BREAK","VALUE",NULL); return TCL_ERROR; }
        } else if (strcmp(opt, "-proc") == 0) {
            if (++i >= objc) return TdbError(interp, "BREAK", "USAGE", "missing value for -proc");
            if (type != TDB_BP_NONE) return TdbError(interp, "BREAK", "TARGET", "conflicting breakpoint target options");
            type = TDB_BP_PROC; procName = objv[i];
        } else if (strcmp(opt, "-method") == 0) {
            if (i+2 >= objc) return TdbError(interp, "BREAK", "USAGE", "missing values for -method");
            if (type != TDB_BP_NONE) return TdbError(interp, "BREAK", "TARGET", "conflicting breakpoint target options");
            type = TDB_BP_METHOD; methodPattern = objv[++i]; methodName = objv[++i];
        } else {
            return TdbError(interp, "BREAK", "OPTION", "unknown breakpoint option");
        }
    }
    if (type == TDB_BP_NONE) return TdbError(interp, "BREAK","TARGET","no breakpoint target specified");
    if (type == TDB_BP_FILE && (!fileObj || line < 0)) return TdbError(interp, "BREAK","TARGET","file breakpoints require -file and -line");
    if (type == TDB_BP_PROC && !procName) return TdbError(interp, "BREAK","TARGET","proc breakpoints require -proc");
    if (type == TDB_BP_METHOD && (!methodPattern || !methodName)) return TdbError(interp, "BREAK","TARGET","method breakpoints require -method pattern name");

    TdbBreakpoint *bp = (TdbBreakpoint *)ckalloc(sizeof(TdbBreakpoint));
    memset(bp, 0, sizeof(TdbBreakpoint));
    bp->type = type; bp->id = state->nextBreakpointId++; bp->line = line;
    if (fileObj) { bp->filePath = TdbMaybeNormalizePath(state, fileObj); }
    if (procName) { bp->procName = procName; Tcl_IncrRefCount(bp->procName); }
    if (methodPattern) { bp->methodPattern = methodPattern; Tcl_IncrRefCount(bp->methodPattern); }
    if (methodName) { bp->methodName = methodName; Tcl_IncrRefCount(bp->methodName); }

    int isNew = 0;
    Tcl_HashEntry *entry = Tcl_CreateHashEntry(&state->breakpoints, (const void*)(intptr_t)bp->id, &isNew);
    Tcl_SetHashValue(entry, bp);
    TdbAdjustCounts(state, type, +1);

    Tcl_SetObjResult(interp, Tcl_NewIntObj(bp->id));
    return TCL_OK;
}

static int
TdbBreakRmCmd(TdbState *state, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
    if (objc != 3) { Tcl_WrongNumArgs(interp, 2, objv, "id"); Tcl_SetErrorCode(interp, "TDB","BREAK","USAGE",NULL); return TCL_ERROR; }
    int id = 0; if (Tcl_GetIntFromObj(interp, objv[2], &id) != TCL_OK) { Tcl_SetErrorCode(interp, "TDB","BREAK","VALUE",NULL); return TCL_ERROR; }
    Tcl_HashEntry *entry = Tcl_FindHashEntry(&state->breakpoints, (const void*)(intptr_t)id);
    if (!entry) return TdbError(interp, "BREAK","UNKNOWN","breakpoint id not found");
    TdbRemoveBreakpointEntry(state, entry);
    Tcl_SetObjResult(interp, Tcl_NewIntObj(id));
    return TCL_OK;
}

static int
TdbBreakClearCmd(TdbState *state, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
    if (objc != 2) { Tcl_WrongNumArgs(interp, 2, objv, NULL); Tcl_SetErrorCode(interp, "TDB","BREAK","USAGE",NULL); return TCL_ERROR; }
    TdbBreakpointClearAll(state);
    Tcl_ResetResult(interp);
    return TCL_OK;
}

static int CompareInts(const void *a, const void *b) { int ia=*(const int*)a, ib=*(const int*)b; return ia<ib?-1:ia>ib?1:0; }

static int
TdbBreakListCmd(TdbState *state, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
    if (objc != 2) { Tcl_WrongNumArgs(interp, 2, objv, NULL); Tcl_SetErrorCode(interp, "TDB","BREAK","USAGE",NULL); return TCL_ERROR; }
    Tcl_Obj *list = Tcl_NewListObj(0, NULL);
    Tcl_HashSearch search; Tcl_HashEntry *entry = Tcl_FirstHashEntry(&state->breakpoints, &search);
    int count = 0; while (entry) { count++; entry = Tcl_NextHashEntry(&search); }
    if (count == 0) { Tcl_SetObjResult(interp, list); return TCL_OK; }
    int *ids = (int*)ckalloc(sizeof(int)*count); int idx=0; entry = Tcl_FirstHashEntry(&state->breakpoints, &search);
    while (entry) { ids[idx++] = (int)(intptr_t)Tcl_GetHashKey(&state->breakpoints, entry); entry = Tcl_NextHashEntry(&search); }
    qsort(ids, count, sizeof(int), CompareInts);
    for (int i=0;i<count;i++) {
        entry = Tcl_FindHashEntry(&state->breakpoints, (const void*)(intptr_t)ids[i]);
        if (!entry) continue; TdbBreakpoint *bp = (TdbBreakpoint*)Tcl_GetHashValue(entry);
        Tcl_ListObjAppendElement(interp, list, TdbBreakpointToDict(interp, bp));
    }
    ckfree(ids);
    Tcl_SetObjResult(interp, list);
    return TCL_OK;
}

static int
TdbBreakCmd(ClientData cd, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
    (void)cd; TdbState *state = TdbGetState(interp);
    if (objc < 2) { Tcl_WrongNumArgs(interp, 1, objv, "add|rm|clear|ls ..."); Tcl_SetErrorCode(interp, "TDB","BREAK","USAGE",NULL); return TCL_ERROR; }
    const char *sub = Tcl_GetString(objv[1]);
    if (strcmp(sub,"add")==0) return TdbBreakAddCmd(state, interp, objc, objv);
    if (strcmp(sub,"rm")==0) return TdbBreakRmCmd(state, interp, objc, objv);
    if (strcmp(sub,"clear")==0) return TdbBreakClearCmd(state, interp, objc, objv);
    if (strcmp(sub,"ls")==0) return TdbBreakListCmd(state, interp, objc, objv);
    return TdbError(interp, "BREAK","SUBCOMMAND","unknown breakpoint subcommand");
}

static int
TdbPauseNowCmd(ClientData cd, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
    (void)cd; const char *reason = "manual";
    if (objc != 1 && objc != 3) { Tcl_WrongNumArgs(interp, 1, objv, "?-reason text?"); Tcl_SetErrorCode(interp, "TDB","PAUSE","USAGE",NULL); return TCL_ERROR; }
    if (objc == 3) {
        if (strcmp(Tcl_GetString(objv[1]), "-reason") != 0) return TdbError(interp, "PAUSE","OPTION","unknown option");
        reason = Tcl_GetString(objv[2]);
    }
    Tcl_Obj *event = Tcl_NewDictObj();
    Tcl_DictObjPut(interp, event, Tcl_NewStringObj("event", -1), Tcl_NewStringObj("stopped", -1));
    Tcl_DictObjPut(interp, event, Tcl_NewStringObj("reason", -1), Tcl_NewStringObj(reason, -1));
    Tcl_DictObjPut(interp, event, Tcl_NewStringObj("file", -1), Tcl_NewStringObj("", -1));
    Tcl_DictObjPut(interp, event, Tcl_NewStringObj("line", -1), Tcl_NewIntObj(-1));
    Tcl_DictObjPut(interp, event, Tcl_NewStringObj("type", -1), Tcl_NewStringObj("eval", -1));
    Tcl_DictObjPut(interp, event, Tcl_NewStringObj("proc", -1), Tcl_NewStringObj("", -1));
    Tcl_DictObjPut(interp, event, Tcl_NewStringObj("cmd", -1), Tcl_NewListObj(0, NULL));
    Tcl_DictObjPut(interp, event, Tcl_NewStringObj("level", -1), Tcl_NewIntObj(0));
    Tdb_SetStopEvent(interp, event);
    Tdb_EnterPauseLoop(interp);
    Tcl_SetObjResult(interp, Tcl_NewStringObj("ok", -1));
    return TCL_OK;
}

/* ----------------------------------------------------------------------
 * Package init
 * ---------------------------------------------------------------------- */

static int
TdbRegisterCommands(Tcl_Interp *interp)
{
    Tcl_CreateObjCommand(interp, "tdb::start", TdbStartCmd, NULL, NULL);
    Tcl_CreateObjCommand(interp, "tdb::stop", TdbStopCmd, NULL, NULL);
    Tcl_CreateObjCommand(interp, "tdb::config", TdbConfigCmd, NULL, NULL);
    Tcl_CreateObjCommand(interp, "tdb::break", TdbBreakCmd, NULL, NULL);
    Tcl_CreateObjCommand(interp, "tdb::_pauseNow", TdbPauseNowCmd, NULL, NULL);
    return TCL_OK;
}

int
Tdb_Init(Tcl_Interp *interp)
{
    if (Tcl_InitStubs(interp, "8.5", 0) == NULL) return TCL_ERROR;
    if (TdbRegisterCommands(interp) != TCL_OK) return TCL_ERROR;
    if (Tcl_PkgProvide(interp, "tdb", "0.1") != TCL_OK) return TCL_ERROR;
    return TCL_OK;
}

int
Tdb_SafeInit(Tcl_Interp *interp)
{
    return Tdb_Init(interp);
}
