#include "anp_connection.h"
#include "anp_exception.h"
#include "anp_cursor.h"
#include "anp_number_as.h"
#include "anp_session_pool.h"
#include "structmember.h"

PyObject* anpNewConnection(PyTypeObject* type, PyObject* args, PyObject* keywordArgs)
{
    AnpConnection* conn = (AnpConnection*)type->tp_alloc(type, 0);
    if (conn != NULL) {
        conn->lock = PyThread_allocate_lock();
        if (conn->lock == NULL) {
            Py_DECREF((PyObject*)conn);
            return NULL;
        }
    }
    return (PyObject*)conn;
}

void anpConnectionRegisterCursor(AnpConnection *conn, AnpCursor *cursor)
{
    if (conn == NULL || cursor == NULL) {
        return;
    }
    cursor->nextCursor = conn->openCursors;
    conn->openCursors = cursor;
}

void anpConnectionUnregisterCursor(AnpConnection *conn, AnpCursor *cursor)
{
    AnpCursor **pp;

    if (conn == NULL || cursor == NULL) {
        return;
    }
    pp = &conn->openCursors;
    while (*pp != NULL) {
        if (*pp == cursor) {
            *pp = cursor->nextCursor;
            cursor->nextCursor = NULL;
            return;
        }
        pp = &(*pp)->nextCursor;
    }
}

void anpConnectionInvalidateCursors(AnpConnection *conn)
{
    AnpCursor *cursor;
    AnpCursor *next;

    if (conn == NULL) {
        return;
    }
    cursor = conn->openCursors;
    conn->openCursors = NULL;
    while (cursor != NULL) {
        next = cursor->nextCursor;
        cursor->nextCursor = NULL;
        if (cursor->hStmt != NULL) {
            yapiReleaseStmt(cursor->hStmt);
            cursor->hStmt = NULL;
        }
        cursor->isOpen = false;
        cursor = next;
    }
}

static int anpConnectionTraverse(AnpConnection* conn, visitproc visit, void* arg)
{
    Py_VISIT(conn->username);
    Py_VISIT(conn->dsn);
    Py_VISIT(conn->pool);
    return 0;
}

static int anpConnectionClear(AnpConnection* conn)
{
    Py_CLEAR(conn->username);
    Py_CLEAR(conn->dsn);
    Py_CLEAR(conn->pool);
    return 0;
}

static void anpFreeConnection(AnpConnection *conn)
{
    PyObject_GC_UnTrack(conn);  /* INFRA-001: untrack before field access */
    if (conn->hConn != NULL) {
        anpConnectionInvalidateCursors(conn);
        if (conn->closeWithRollback && !conn->autocommit) {
            Py_BEGIN_ALLOW_THREADS
            (void)yapiRollback(conn->hConn);
            Py_END_ALLOW_THREADS
        }
        if (conn->hConnPool != NULL) {
            Py_BEGIN_ALLOW_THREADS
            yapiConnectionGiveBack(conn->hConn);
            Py_END_ALLOW_THREADS
        } else {
            Py_BEGIN_ALLOW_THREADS
            yapiReleaseConn(conn->hConn);
            Py_END_ALLOW_THREADS
        }
        conn->hConn = NULL;
    }
    anpSessionPoolUntrackConnection((PyObject*)conn);
    Py_CLEAR(conn->pool);
    Py_CLEAR(conn->username);
    Py_CLEAR(conn->dsn);
    if (conn->lock != NULL) {
        PyThread_free_lock(conn->lock);
        conn->lock = NULL;
    }
    Py_TYPE(conn)->tp_free((PyObject*) conn);
}

int anpGetModule(PyTypeObject *type, PyObject **module,
        PyObject **name)
{
    *module = PyObject_GetAttrString( (PyObject*) type, "__module__");
    if (*module == NULL){
        return -1;
    }
    *name = PyObject_GetAttrString( (PyObject*) type, "__name__");
    if (*name == NULL) {
        Py_DECREF(*module);
        return -1;
    }
    return 0;
}

static PyObject* anpReprConnection(AnpConnection* connection)
{
    PyObject* module;
    PyObject* name;

    if (anpGetModule(Py_TYPE(connection), &module, &name) < 0) {
        return NULL;
    }
    
    PyObject* format = PyUnicode_FromString("%s.%s to %s@%s");
    PyObject* user = connection->username ? connection->username : Py_None;
    PyObject* dsn = connection->dsn ? connection->dsn : Py_None;
    PyObject* tuple = PyTuple_Pack(4, module, name, user, dsn);
    PyObject* result = tuple ? PyUnicode_Format(format, tuple) : NULL;
    Py_XDECREF(tuple);
    Py_DECREF(format);  /* LEAK-002: release format + tuple */

    Py_DECREF(module);
    Py_DECREF(name);
    return result;
}

static int anpConnectionSplitComponent(PyObject *sourceObj, const char *splitString, const char *methodName,
                                       PyObject **beforePartObj, PyObject **afterPartObj)
{
    Py_ssize_t size, pos;
    PyObject *posObj;

    posObj = PyObject_CallMethod(sourceObj, methodName, "s", splitString);
    if (!posObj)
        return -1;
    pos = PyLong_AsLong(posObj);
    Py_DECREF(posObj);
    if (PyErr_Occurred())
        return -1;
    if (pos < 0) {
        *beforePartObj = *afterPartObj = NULL;
    } else {
        size = PySequence_Size(sourceObj);
        if (PyErr_Occurred())
            return -1;
        *afterPartObj = PySequence_GetSlice(sourceObj, pos + 1, size);
        if (!*afterPartObj)
            return -1;
        *beforePartObj = PySequence_GetSlice(sourceObj, 0, pos);
        if (!*beforePartObj) {
            Py_DECREF(*afterPartObj);
            *afterPartObj = NULL;
            return -1;
        }
    }
    return 0;
}

static int anpConnectionInit(AnpConnection *conn, PyObject *args,
                             PyObject *keywordArgs)
{
    /* LIF-001: reject repeated __init__ (would leak the previous session). */
    if (conn->hConn != NULL) {
        anpRaiseExceptionFromString(anpInterfaceErrorException, "already connected");
        return -1;
    }

    PyObject *dsnObj, *userObj, *passwordObj, *numberAsObj;
    int closeWithRollback = 0;
    PyObject *useNativeTypeObj = Py_False;
    PyObject *beforePartObj, *afterPartObj;
    static char* kwlist[] = {"dsn", "user", "password", "number_as",
                             "close_with_rollback", "use_native_type", NULL};
    dsnObj = userObj = passwordObj = numberAsObj = NULL;
    beforePartObj = afterPartObj = NULL;
    if (!PyArg_ParseTupleAndKeywords(args, keywordArgs, "O|OO$OpO!", kwlist,
                                     &dsnObj, &userObj, &passwordObj,
                                     &numberAsObj, &closeWithRollback,
                                     &PyBool_Type, &useNativeTypeObj)) {
        return -1;
    }

    conn->numberAs = ANP_NUMBER_AS_DECIMAL;
    conn->closeWithRollback = closeWithRollback != 0;
    conn->useNativeType = useNativeTypeObj == Py_True;
    if (anpParseNumberAs(numberAsObj, &conn->numberAs) < 0) {
        return -1;
    }

    if (anpEnv == NULL && yapiAllocEnv(&anpEnv) != YAPI_SUCCESS) {
        return anpRaiseAndReturnIntException();
    }

    Py_XINCREF(dsnObj);
    conn->dsn = dsnObj;
    Py_XINCREF(userObj);
    conn->username = userObj;
    Py_XINCREF(passwordObj);

    if (conn->dsn && !userObj && !passwordObj) {
        if (anpConnectionSplitComponent(conn->dsn, "/", "find", &beforePartObj,
                                        &afterPartObj) < 0) {
            return -1;
        }
        if (beforePartObj) {
            Py_DECREF(conn->dsn);
            conn->dsn = NULL;
            conn->username = beforePartObj;
            passwordObj = afterPartObj;
            if (anpConnectionSplitComponent(passwordObj, "@", "rfind", &beforePartObj, &afterPartObj) < 0) {
                return -1;
            }
            if (beforePartObj) {
                Py_DECREF(passwordObj);
                passwordObj = beforePartObj;
                conn->dsn = afterPartObj;
            }
        }
    }
    if (!conn->dsn || !conn->username || !passwordObj) {
        anpRaiseExceptionFromString(anpDatabaseErrorException, "invalid connect info");
        return -1;
    }

    YapiResult res;
    const char *dsn = PyUnicode_AsUTF8(conn->dsn);
    const char *user = PyUnicode_AsUTF8(conn->username);
    const char *password = PyUnicode_AsUTF8(passwordObj);
    /* CP-005: reject a non-str dsn/user/password (PyUnicode_AsUTF8 returned NULL
     * with a TypeError pending) instead of calling strlen(NULL). */
    if (!dsn || !user || !password) {
        Py_XDECREF(passwordObj);
        return -1;
    }

    // NATIVE-003 positive bound: reject oversized params before yapiConnect's int16 narrowing.
    size_t dsnLen = strlen(dsn);
    size_t userLen = strlen(user);
    size_t passwordLen = strlen(password);
    if (dsnLen > INT16_MAX || userLen > INT16_MAX || passwordLen > INT16_MAX) {
        const char* field = (dsnLen > INT16_MAX) ? "dsn" : ((userLen > INT16_MAX) ? "user" : "password");
        size_t over = (dsnLen > INT16_MAX) ? dsnLen : ((userLen > INT16_MAX) ? userLen : passwordLen);
        char msg[128];
        snprintf(msg, sizeof(msg), "%s length %zu exceeds the limit 32767", field, over);
        anpRaiseExceptionFromString(anpProgrammingErrorException, msg);
        Py_XDECREF(passwordObj);
        return -1;
    }

    Py_BEGIN_ALLOW_THREADS
        res = yapiConnect(anpEnv, dsn, dsnLen, user, userLen, password, passwordLen, &conn->hConn);
    Py_END_ALLOW_THREADS

    Py_XDECREF(passwordObj);
    if (res != YAPI_SUCCESS) {
        conn->hConn = NULL;
        return anpRaiseAndReturnIntException();
    }

    uint32_t charset = YAPI_CHARSET_UTF8;
    if (yapiSetEnvAttr(anpEnv, YAPI_ATTR_CHARSET_CODE, &charset, sizeof(uint32_t)) != YAPI_SUCCESS) {
        return anpRaiseAndReturnIntException();
    }

    return 0;
}

static PyObject *anpConnectionCloseInner(AnpConnection *conn, PyObject *args);

static PyObject *anpConnectionClose(AnpConnection *conn, PyObject *args)
{
    if (conn->lock != NULL) {
        Py_BEGIN_ALLOW_THREADS
        PyThread_acquire_lock(conn->lock, 1);  /* release GIL while waiting */
        Py_END_ALLOW_THREADS
    }
    PyObject* r = anpConnectionCloseInner(conn, args);
    if (conn->lock != NULL) {
        PyThread_release_lock(conn->lock);
    }
    return r;
}

static PyObject *anpConnectionCloseInner(AnpConnection *conn, PyObject *args)
{
    if (!anpConnectionIsConnected(conn)) {
        return NULL;
    }

    if (conn->hConn != NULL) {
        /* Drop Python-owned stmts before GiveBack/Disconnect frees them again. */
        anpConnectionInvalidateCursors(conn);
        if (conn->closeWithRollback && !conn->autocommit) {
            YapiResult rollbackResult;
            Py_BEGIN_ALLOW_THREADS
            rollbackResult = yapiRollback(conn->hConn);
            Py_END_ALLOW_THREADS
            if (rollbackResult != YAPI_SUCCESS) {
                return anpRaiseAndReturnNullException();
            }
        }
        if (conn->hConnPool != NULL) {
            YapiResult giveBackResult;
            Py_BEGIN_ALLOW_THREADS
            giveBackResult = yapiConnectionGiveBack(conn->hConn);
            Py_END_ALLOW_THREADS
            if (giveBackResult != YAPI_SUCCESS) {
                char msg[128];
                snprintf(msg, sizeof(msg),
                         "connection give-back failed (error code %d)", (int)giveBackResult);
                anpSessionPoolUntrackConnection((PyObject*)conn);
                conn->hConn = NULL;  /* CP-012: invalidated; never give back twice */
                return anpRaiseExceptionFromString(anpDatabaseErrorException, msg);
            }
        } else {
            Py_BEGIN_ALLOW_THREADS
            yapiDisconnect(conn->hConn);
            Py_END_ALLOW_THREADS
        }
        conn->hConn = NULL;
    }
    anpSessionPoolUntrackConnection((PyObject*)conn);
    Py_RETURN_NONE;
}

static PyObject *anpConnectionCommitInner(AnpConnection *conn, PyObject *args);

static PyObject *anpConnectionCommit(AnpConnection *conn, PyObject *args)
{
    if (conn->lock != NULL) {
        Py_BEGIN_ALLOW_THREADS
        PyThread_acquire_lock(conn->lock, 1);  /* release GIL while waiting */
        Py_END_ALLOW_THREADS
    }
    PyObject* r = anpConnectionCommitInner(conn, args);
    if (conn->lock != NULL) {
        PyThread_release_lock(conn->lock);
    }
    return r;
}

static PyObject *anpConnectionCommitInner(AnpConnection *conn, PyObject *args)
{
    YapiResult ret;
    if (conn->hConn == NULL) {
        /* R1: cx_Oracle asserts DatabaseError for commit/rollback after close. */
        anpRaiseExceptionFromString(anpDatabaseErrorException, "not connected");
        return NULL;
    }
    if (conn->autocommit) {
        return anpRaiseExceptionFromString(anpNotSupportedException, "Cannot commit when autocommit is enabled.");
    }
    
    Py_BEGIN_ALLOW_THREADS
    ret = yapiCommit(conn->hConn);
    Py_END_ALLOW_THREADS
    if (ret != YAPI_SUCCESS) {
        return anpRaiseAndReturnNullException();
    }
    Py_RETURN_NONE;
}

static PyObject *anpConnectionRollbackInner(AnpConnection *conn, PyObject *args);

static PyObject *anpConnectionRollback(AnpConnection *conn, PyObject *args)
{
    if (conn->lock != NULL) {
        Py_BEGIN_ALLOW_THREADS
        PyThread_acquire_lock(conn->lock, 1);  /* release GIL while waiting */
        Py_END_ALLOW_THREADS
    }
    PyObject* r = anpConnectionRollbackInner(conn, args);
    if (conn->lock != NULL) {
        PyThread_release_lock(conn->lock);
    }
    return r;
}

static PyObject *anpConnectionRollbackInner(AnpConnection *conn, PyObject *args)
{
    YapiResult ret;
    if (conn->hConn == NULL) {
        /* R1: cx_Oracle asserts DatabaseError for commit/rollback after close. */
        anpRaiseExceptionFromString(anpDatabaseErrorException, "not connected");
        return NULL;
    }
    if (conn->autocommit) {
        return anpRaiseExceptionFromString(anpNotSupportedException, "Cannot rollback when autocommit is enabled.");
    }
    Py_BEGIN_ALLOW_THREADS
    ret = yapiRollback(conn->hConn);
    Py_END_ALLOW_THREADS
    if (ret != YAPI_SUCCESS) {
        return anpRaiseAndReturnNullException();
    }
    Py_RETURN_NONE;
}

static PyObject *anpConnectionNewCursor(AnpConnection *conn, PyObject *args,
                                        PyObject *keywordArgs)
{
    PyObject *cursorArgs, *callResult, *tempArg;
    Py_ssize_t argsCount = 0, i;

    if (!anpConnectionIsConnected(conn)) {
        return NULL;
    }

    if (args) {
        argsCount = PyTuple_GET_SIZE(args);
    }
    cursorArgs = PyTuple_New(1 + argsCount);
    if (!cursorArgs) {
        return NULL;
    }
    
    Py_INCREF(conn);
    PyTuple_SET_ITEM(cursorArgs, 0, (PyObject*) conn);
    for (i = 0; i < argsCount; i++) {
        tempArg = PyTuple_GET_ITEM(args, i);
        Py_INCREF(tempArg);
        PyTuple_SET_ITEM(cursorArgs, i + 1, tempArg);
    }
    callResult = PyObject_Call( (PyObject*) &anchorPyTypeCursor, cursorArgs,
                            keywordArgs);
    Py_DECREF(cursorArgs);
    return callResult;
}

bool anpConnectionIsConnected(AnpConnection *conn)
{
    if (conn->hConn == NULL) {
        anpRaiseExceptionFromString(anpInterfaceErrorException, "not connected");
        return YAPI_FALSE;
    }
    return YAPI_TRUE;
}

static PyObject *anpGetAutoCommit(AnpConnection *conn, void *unused)
{
    if (!anpConnectionIsConnected(conn)) {
        return NULL;  /* CP-004 */
    }
    int32_t len;
    if (yapiGetConnAttr(conn->hConn, YAPI_ATTR_AUTOCOMMIT, &conn->autocommit, sizeof(conn->autocommit), &len) !=
        YAPI_SUCCESS) {
        return anpRaiseAndReturnNullException();
    }

    if (conn->autocommit){
        Py_RETURN_TRUE;
    } else {
        Py_RETURN_FALSE;
    }
}


static int anpSetAutoCommit(AnpConnection *conn, PyObject *value, void *closure)
{
    if (!anpConnectionIsConnected(conn)) {
        return -1;  /* CP-004 */
    }
    if (!PyBool_Check(value)) {
        PyErr_SetString(PyExc_TypeError,
                        "The autocommit attribute value must be a bool");
        return -1;
    }
    conn->autocommit =  (value == Py_True);
    int32_t aCommit = conn->autocommit;
    if (yapiSetConnAttr(conn->hConn, YAPI_ATTR_AUTOCOMMIT, &aCommit, sizeof(aCommit)) != YAPI_SUCCESS) {
        return anpRaiseAndReturnIntException();
    }

    return 0;
}

static PyObject *anpGetNumberAs(AnpConnection *conn, void *unused)
{
    return PyUnicode_FromString(anpNumberAsToString(conn->numberAs));
}

static PyObject *anpGetCloseWithRollback(AnpConnection *conn, void *unused)
{
    if (conn->closeWithRollback) {
        Py_RETURN_TRUE;
    }
    Py_RETURN_FALSE;
}

static PyObject *anpGetUseNativeType(AnpConnection *conn, void *unused)
{
    return PyBool_FromLong(conn->useNativeType);
}

static PyObject *yaspyConnection_contextManagerEnter(AnpConnection *conn, PyObject* args)
{
    if (!anpConnectionIsConnected(conn)) {
        return NULL;
    }

    Py_INCREF(conn);
    return (PyObject*) conn;
}

static PyObject *yaspyConnection_contextManagerExit(AnpConnection *conn, PyObject* args)
{
    PyObject *excType, *excValue, *excTraceback, *result;

    if (!PyArg_ParseTuple(args, "OOO", &excType, &excValue, &excTraceback)) {
        return NULL;
    }

    result = anpConnectionClose(conn, NULL);
    if (result == NULL) {
        return NULL;
    }

    Py_DECREF(result);
    Py_INCREF(Py_False);
    return Py_False;
}

static PyMethodDef anpMethods[] = {
        { "close",    (PyCFunction) anpConnectionClose,     METH_NOARGS },
        { "commit",   (PyCFunction) anpConnectionCommit,    METH_NOARGS },
        { "rollback", (PyCFunction) anpConnectionRollback,  METH_NOARGS },
        { "cursor",   (PyCFunction) anpConnectionNewCursor, METH_VARARGS | METH_KEYWORDS },
        { "__enter__", (PyCFunction) yaspyConnection_contextManagerEnter,  METH_NOARGS },
        { "__exit__", (PyCFunction) yaspyConnection_contextManagerExit,    METH_VARARGS },
        { NULL }
};

static PyMemberDef anpMembers[] = {
        { "username",         T_OBJECT, offsetof(AnpConnection, username), READONLY },
        { "dsn",              T_OBJECT, offsetof(AnpConnection, dsn),      READONLY },
        { NULL }
};

static PyGetSetDef anpCalcMembers[] = {
    {"autocommit", (getter) anpGetAutoCommit, (setter)anpSetAutoCommit, 0, 0},
    {"number_as", (getter) anpGetNumberAs, NULL, 0, 0},
    {"close_with_rollback", (getter) anpGetCloseWithRollback, NULL, 0, 0},
    {"use_native_type", (getter) anpGetUseNativeType, NULL, 0, 0},
    {NULL}
};

PyTypeObject anchorPyTypeConnection = {
        PyVarObject_HEAD_INIT(NULL, 0)
        .tp_name = "yaspy.Connection",
        .tp_basicsize = sizeof(AnpConnection),
        .tp_dealloc = (destructor) anpFreeConnection,
        .tp_repr = (reprfunc) anpReprConnection,
        .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE | Py_TPFLAGS_HAVE_GC,  /* INFRA-001 */
        .tp_traverse = (traverseproc) anpConnectionTraverse,
        .tp_clear = (inquiry) anpConnectionClear,
        .tp_weaklistoffset = offsetof(AnpConnection, weakreflist),
        .tp_methods = anpMethods,
        .tp_members = anpMembers,
        .tp_getset = anpCalcMembers,
        .tp_init = (initproc) anpConnectionInit,
        .tp_new = (newfunc) anpNewConnection,
};

YapiResult anpRegistConnection(PyObject* module)
{
    PyType_Ready(&anchorPyTypeConnection);

    Py_INCREF(&anchorPyTypeConnection);
    if (PyModule_AddObject(module, "Connection", (PyObject*) &anchorPyTypeConnection) < 0) {
        return YAPI_ERROR;
    }


    Py_INCREF(&anchorPyTypeConnection);
    if (PyModule_AddObject(module, "connect", (PyObject*) &anchorPyTypeConnection) < 0) {
        return YAPI_ERROR;
    }
    return YAPI_SUCCESS;
}
