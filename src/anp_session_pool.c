#include "anp_session_pool.h"
#include "anp_exception.h"
#include "anp_connection.h"
#include "anp_number_as.h"

/* Remove a connection from its pool's outstanding set (no-op if untracked). */
void anpSessionPoolUntrackConnection(PyObject* connObj)
{
    AnpConnection* conn = (AnpConnection*)connObj;
    if (conn->pool == NULL) {
        return;
    }
    AnpSessionPool* owner = (AnpSessionPool*)conn->pool;
    if (owner->conns == NULL) {
        return;
    }
    Py_ssize_t idx = PySequence_Index(owner->conns, connObj);
    if (idx >= 0) {
        (void)PySequence_DelItem(owner->conns, idx);
    }
    PyErr_Clear();
}

static int anpSessionPoolTraverse(AnpSessionPool* pool, visitproc visit, void* arg)
{
    Py_VISIT(pool->username);
    Py_VISIT(pool->dsn);
    Py_VISIT(pool->password);
    Py_VISIT(pool->conns);
    return 0;
}

static int anpSessionPoolClear(AnpSessionPool* pool)
{
    /* INFRA-001: break the conn->pool -> pool->conns reference cycle. Invalidate
     * outstanding acquired connections (hConn=NULL) BEFORE destroying the C pool
     * so their dealloc never GiveBack into a destroyed pool. */
    if (pool->conns != NULL) {
        Py_ssize_t n = PyList_Size(pool->conns);
        for (Py_ssize_t i = 0; i < n; i++) {
            AnpConnection* c = (AnpConnection*)PyList_GET_ITEM(pool->conns, i);
            if (c != NULL) {
                c->hConn = NULL;
                Py_CLEAR(c->pool);
            }
        }
        Py_CLEAR(pool->conns);
    }
    if (pool->hConnPool != NULL) {
        Py_BEGIN_ALLOW_THREADS
        yapiConnectionPoolDestroy(pool->hConnPool, pool->mode);
        yapiReleaseConnectionPool(pool->hConnPool);
        Py_END_ALLOW_THREADS
        pool->hConnPool = NULL;
    }
    Py_CLEAR(pool->username);
    Py_CLEAR(pool->password);
    Py_CLEAR(pool->dsn);
    return 0;
}

static void anpSessionPoolFree(AnpSessionPool* pool)
{
    PyObject_GC_UnTrack(pool);  /* INFRA-001: untrack before field access */
    anpSessionPoolClear(pool);
    Py_TYPE(pool)->tp_free((PyObject*)pool);
}

static PyObject* anpSessionPoolRepr(AnpSessionPool* pool)
{
    PyObject* module;
    PyObject* name;

    if (anpGetModule(Py_TYPE(pool), &module, &name) < 0) {
        return NULL;
    }
    
    PyObject* format = PyUnicode_FromString("%s.%s to %s@%s");
    PyObject* user = pool->username ? pool->username : Py_None;
    PyObject* dsn = pool->dsn ? pool->dsn : Py_None;
    PyObject* tuple = PyTuple_Pack(4, module, name, user, dsn);
    PyObject* result = tuple ? PyUnicode_Format(format, tuple) : NULL;
    Py_XDECREF(tuple);
    Py_DECREF(format);  /* CP-008: leak */

    Py_DECREF(module);
    Py_DECREF(name);
    return result;
}

static int anpSessionPoolInit(AnpSessionPool* pool, PyObject* args, PyObject* keywordArgs)
{
    const char * dsn, *user, *password;
    static char* kwlist[] = {"user", "password", "dsn", "min", "max", "increment",
                             "getmode", "number_as", "close_with_rollback", "use_native_type", NULL};
    uint32_t min = 1, max = 4, increment = 1, mode = 1, get_mode = 1;
    PyObject *numberAsObj = NULL;
    int closeWithRollback = 0;
    PyObject *useNativeTypeObj = Py_False;
    if (!PyArg_ParseTupleAndKeywords(args, keywordArgs, "sss|iiii$OpO!", kwlist,
                                     &user, &password, &dsn, &min, &max,
                                     &increment, &get_mode, &numberAsObj,
                                     &closeWithRollback, &PyBool_Type,
                                     &useNativeTypeObj)) {
        return -1;
    }

    if (get_mode != 1) {
        anpRaiseExceptionFromString(anpInterfaceErrorException, "get mode must be 1");
        return -1;
    }

    /* CP-009: reject repeated __init__ on the same pool object (otherwise the
     * previous pool/sessions leak; refuse rather than silently stack). */
    if (pool->hConnPool != NULL) {
        anpRaiseExceptionFromString(anpInterfaceErrorException, "already created");
        return -1;
    }

    /* CP-006: reject oversized dsn/user/password before the (int16_t) narrowing
     * in yapiConnectionPoolCreate, otherwise a long password is silently
     * truncated and can still authenticate (matches connect()'s NATIVE-003 guard). */
    {
        size_t dsnLen = strlen(dsn), userLen = strlen(user), passwordLen = strlen(password);
        if (dsnLen > INT16_MAX || userLen > INT16_MAX || passwordLen > INT16_MAX) {
            const char* field = (dsnLen > INT16_MAX) ? "dsn" : ((userLen > INT16_MAX) ? "user" : "password");
            size_t over = (dsnLen > INT16_MAX) ? dsnLen : ((userLen > INT16_MAX) ? userLen : passwordLen);
            char msg[128];
            snprintf(msg, sizeof(msg), "%s length %zu exceeds the limit 32767", field, over);
            anpRaiseExceptionFromString(anpProgrammingErrorException, msg);
            return -1;
        }
    }

    pool->numberAs = ANP_NUMBER_AS_DECIMAL;
    pool->closeWithRollback = closeWithRollback != 0;
    pool->useNativeType = useNativeTypeObj == Py_True;
    if (anpParseNumberAs(numberAsObj, &pool->numberAs) < 0) {
        return -1;
    }

    if (anpEnv == NULL && yapiAllocEnv(&anpEnv) != YAPI_SUCCESS) {
        return anpRaiseAndReturnIntException();
    }
    if (yapiAllocConnectionPool(anpEnv, &pool->hConnPool) != YAPI_SUCCESS) {
        return anpRaiseAndReturnIntException();
    }

    pool->username = PyUnicode_FromString(user);
    pool->password = PyUnicode_FromString(password);
    pool->dsn = PyUnicode_FromString(dsn);
    pool->minSessions = min;
    pool->maxSessions = max;
    pool->sessionIncrement = increment;
    pool->mode = mode;
    pool->conns = PyList_New(0);
    if (pool->conns == NULL) {
        return -1;
    }

    YapiResult res;
    Py_BEGIN_ALLOW_THREADS
    res = yapiConnectionPoolCreate(pool->hConnPool, dsn, (int16_t)strlen(dsn), (uint32_t)pool->minSessions,
                                   (uint32_t)pool->maxSessions, (uint32_t)pool->sessionIncrement, user,
                                   (int16_t)strlen(user), password, (int16_t)strlen(password), (uint32_t)pool->mode);
    Py_END_ALLOW_THREADS

    if (res != YAPI_SUCCESS) {
        return anpRaiseAndReturnIntException();
    }

    uint32_t charset = YAPI_CHARSET_UTF8;
    if (yapiSetEnvAttr(anpEnv, YAPI_ATTR_CHARSET_CODE, &charset, sizeof(uint32_t)) != YAPI_SUCCESS) {
        return anpRaiseAndReturnIntException();
    }

    return 0;
}

static PyObject* anpSessionPoolNew(PyTypeObject* type, PyObject* args, PyObject* keywordArgs)
{
    return type->tp_alloc(type, 0);
}

bool anpSessionPoolIsCreated(AnpSessionPool* pool)
{
    if (pool->hConnPool == NULL) {
        anpRaiseExceptionFromString(anpInterfaceErrorException, "not created");
        return YAPI_FALSE;
    }
    return YAPI_TRUE;
}

static PyObject *anpConnectionGet(AnpSessionPool *pool, PyObject *args)
{
    if (!anpSessionPoolIsCreated(pool)) {
        return NULL;
    }

    AnpConnection* conn = (AnpConnection*)anpNewConnection(&anchorPyTypeConnection, NULL, NULL);

    YapiResult res;
    Py_BEGIN_ALLOW_THREADS
    res = yapiConnectionGet(pool->hConnPool, &conn->hConn);
    Py_END_ALLOW_THREADS

    if (res != YAPI_SUCCESS) {
        Py_DECREF(conn);  /* CP-007: leak on acquire failure */
        return anpRaiseAndReturnNullException();
    }
    conn->hConnPool = pool->hConnPool;
    conn->numberAs = pool->numberAs;
    conn->closeWithRollback = pool->closeWithRollback;
    conn->useNativeType = pool->useNativeType;
    /* CP-003: backfill username/dsn so repr(conn) does not deref NULL. */
    conn->username = pool->username;
    Py_XINCREF(conn->username);
    conn->dsn = pool->dsn;
    Py_XINCREF(conn->dsn);
    /* CP-002: hold a strong reference to the pool + track this connection so it
     * can be invalidated if the pool is closed/destroyed while it is borrowed. */
    conn->pool = (PyObject*)pool;
    Py_INCREF(pool);
    if (PyList_Append(pool->conns, (PyObject*)conn) < 0) {
        /* INFRA-003: give the connection back + DECREF (keep original exception;
         * dealloc sees hConn==NULL so it will not GiveBack again). */
        conn->pool = NULL;
        Py_DECREF(pool);
        if (conn->hConn != NULL) {
            Py_BEGIN_ALLOW_THREADS
            yapiConnectionGiveBack(conn->hConn);
            Py_END_ALLOW_THREADS
            conn->hConn = NULL;
        }
        Py_DECREF(conn);
        return anpRaiseAndReturnNullException();
    }
    return (PyObject*)conn;
}

static PyObject *anpConnectionRelease(AnpSessionPool *pool, PyObject* args, PyObject* keywordArgs)
{
    if (!anpSessionPoolIsCreated(pool)) {
        return NULL;
    }

    static char *keywordList[] = { "connection", NULL };
    AnpConnection* conn = NULL;
    if (!PyArg_ParseTupleAndKeywords(args, keywordArgs, "O!", keywordList, &anchorPyTypeConnection, &conn)) {
        return NULL;
    }
    if (!anpConnectionIsConnected(conn)) {
        return NULL;
    }
    /* CP-010: the connection must belong to this pool. */
    if (conn->hConnPool != pool->hConnPool) {
        anpRaiseExceptionFromString(anpInterfaceErrorException, "connection does not belong to this pool");
        return NULL;
    }

    /* INFRA-004: serialize the rollback/give-back round-trip with conn->lock so
     * pool.release cannot interleave with an in-flight execute. */
    if (conn->lock != NULL) {
        Py_BEGIN_ALLOW_THREADS
        PyThread_acquire_lock(conn->lock, 1);
        Py_END_ALLOW_THREADS
    }

    /* Same as connection.close: invalidate cursors before GiveBack. */
    anpConnectionInvalidateCursors(conn);

    if (conn->closeWithRollback && !conn->autocommit) {
        YapiResult rollbackResult;
        Py_BEGIN_ALLOW_THREADS
        rollbackResult = yapiRollback(conn->hConn);
        Py_END_ALLOW_THREADS
        if (rollbackResult != YAPI_SUCCESS) {
            if (conn->lock != NULL) { PyThread_release_lock(conn->lock); }
            return anpRaiseAndReturnNullException();
        }
    }

    YapiResult res;
    Py_BEGIN_ALLOW_THREADS
    res = yapiConnectionGiveBack(conn->hConn);
    Py_END_ALLOW_THREADS

    /* CP-001: the C wrapper may already be freed even on GiveBack failure, so
     * null the handle unconditionally to avoid a second GiveBack (double free)
     * from del conn / conn.close(). */
    conn->hConn = NULL;
    /* CP-002: untrack the connection from the pool's outstanding set. */
    if (conn->pool != NULL) {
        AnpSessionPool* owner = (AnpSessionPool*)conn->pool;
        if (owner->conns != NULL) {
            Py_ssize_t idx = PySequence_Index(owner->conns, (PyObject*)conn);
            if (idx >= 0) {
                (void)PySequence_DelItem(owner->conns, idx);
            }
            PyErr_Clear();
        }
    }

    if (conn->lock != NULL) {
        PyThread_release_lock(conn->lock);
    }

    if (res != YAPI_SUCCESS) {
        return anpRaiseAndReturnNullException();
    }
    Py_RETURN_NONE;
}

static PyObject* anpSessionPoolClose(AnpSessionPool* pool)
{
    if (!anpSessionPoolIsCreated(pool)) {
        return NULL;
    }

    /* CP-002: invalidate any outstanding acquired connections before destroying
     * the C pool so they never observe a dangling hConn. */
    if (pool->conns != NULL) {
        Py_ssize_t n = PyList_Size(pool->conns);
        for (Py_ssize_t i = 0; i < n; i++) {
            AnpConnection* c = (AnpConnection*)PyList_GET_ITEM(pool->conns, i);
            if (c != NULL) {
                c->hConn = NULL;
            }
        }
    }

    if (pool->hConnPool != NULL) {
        YapiResult res;
        Py_BEGIN_ALLOW_THREADS
        res = yapiConnectionPoolDestroy(pool->hConnPool, pool->mode);
        Py_END_ALLOW_THREADS
        if (res != YAPI_SUCCESS) {
            return anpRaiseAndReturnNullException();
        }
        pool->hConnPool = NULL;  /* CP-011: close the state machine */
    }
    Py_RETURN_NONE;
}

static PyObject *anpSessionPoolGetNumberAs(AnpSessionPool *pool, void *unused)
{
    return PyUnicode_FromString(anpNumberAsToString(pool->numberAs));
}

static PyObject *anpSessionPoolGetCloseWithRollback(AnpSessionPool *pool, void *unused)
{
    if (pool->closeWithRollback) {
        Py_RETURN_TRUE;
    }
    Py_RETURN_FALSE;
}

static PyObject *anpSessionPoolGetUseNativeType(AnpSessionPool *pool, void *unused)
{
    return PyBool_FromLong(pool->useNativeType);
}

static PyMethodDef anpSessionPoolMethods[] = {
        { "close",    (PyCFunction) anpSessionPoolClose, METH_NOARGS },
        { "release",   (PyCFunction) anpConnectionRelease, METH_VARARGS | METH_KEYWORDS },
        { "acquire", (PyCFunction) anpConnectionGet, METH_NOARGS },
        { NULL }
};

static PyMemberDef anpSessionPoolMembers[] = {
        { "username", T_OBJECT, offsetof(AnpSessionPool, username), READONLY },
        { "password", T_OBJECT, offsetof(AnpSessionPool, password), READONLY },
        { "dsn", T_OBJECT, offsetof(AnpSessionPool, dsn), READONLY },
        { "min", T_INT, offsetof(AnpSessionPool, minSessions), READONLY },
        { "max", T_INT, offsetof(AnpSessionPool, maxSessions), READONLY },
        { "increment", T_INT, offsetof(AnpSessionPool, sessionIncrement), READONLY },
        { NULL }
};

static PyGetSetDef anpSessionPoolCalcMembers[] = {
    {"number_as", (getter) anpSessionPoolGetNumberAs, NULL, 0, 0},
    {"close_with_rollback", (getter) anpSessionPoolGetCloseWithRollback, NULL, 0, 0},
    {"use_native_type", (getter) anpSessionPoolGetUseNativeType, NULL, 0, 0},
    {NULL}
};

PyTypeObject anchorPyTypeSessionPool = {
        PyVarObject_HEAD_INIT(NULL, 0)
        .tp_name = "yaspy.SessionPool",
        .tp_basicsize = sizeof(AnpSessionPool),
        .tp_dealloc = (destructor) anpSessionPoolFree,
        .tp_repr = (reprfunc) anpSessionPoolRepr,
        .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE | Py_TPFLAGS_HAVE_GC,  /* INFRA-001 */
        .tp_traverse = (traverseproc) anpSessionPoolTraverse,
        .tp_clear = (inquiry) anpSessionPoolClear,
        .tp_weaklistoffset = offsetof(AnpSessionPool, weakreflist),
        .tp_methods = anpSessionPoolMethods,
        .tp_members = anpSessionPoolMembers,
        .tp_getset = anpSessionPoolCalcMembers,
        .tp_init = (initproc) anpSessionPoolInit,
        .tp_new = (newfunc) anpSessionPoolNew,
};
