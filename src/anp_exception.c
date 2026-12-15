#include "anp_exception.h"
#include "structmember.h"

PyObject *anpWarningException = NULL;
PyObject *anpErrorException = NULL;
PyObject *anpInterfaceErrorException = NULL;
PyObject *anpDatabaseErrorException = NULL;
PyObject *anpDataErrorException = NULL;
PyObject *anpOperationalErrorException = NULL;
PyObject *anpIntegrityErrorException = NULL;
PyObject *anpInternalErrorException = NULL;
PyObject *anpProgrammingErrorException = NULL;
PyObject *anpNotSupportedException = NULL;

static void anpErrorFree(AnpError *error)
{
    Py_CLEAR(error->message);
    Py_CLEAR(error->sqlStat);
    PyObject_Del(error);
}

static PyObject *anpErrorNew(PyTypeObject *type, PyObject *args,
                             PyObject *keywordArgs)
{
    PyObject *message;
    uint32_t code;
    AnpError *error;
    uint32_t line;
    uint32_t column;

    if (!PyArg_ParseTuple(args, "OIII", &message, &code, &line, &column)) {
        return NULL;
    }
    error = (AnpError*) type->tp_alloc(type, 0);
    if (!error) {
        return NULL;
    }
    
    error->code = code;
    error->line = line;
    error->column = column;
    Py_INCREF(message);
    error->message = message;

    return (PyObject*) error;
}

static int anpModuleSetException(PyObject *module, PyObject **exception,
                                 char *name, PyObject *baseException)
{
    char buffer[100];

    sprintf(buffer, "yaspy.%s", name);
    *exception = PyErr_NewException(buffer, baseException, NULL);
    if (*exception == NULL) {
        return -1;
    }
    return PyModule_AddObject(module, name, *exception);
}

static PyObject *anpErrorReduce(AnpError *error)
{
    return Py_BuildValue("(O(OIII))", Py_TYPE(error), error->message,
                         error->code, error->line, error->column);
}

static PyObject *anpErrorStr(AnpError *error)
{
    /* ERR-002: errCodeMsg was 30 bytes -> sprintf overflow for large uint32_t
     * line/column (10 digits each). Use a 64-byte buffer + snprintf (truncation
     * safe) + %u for the unsigned fields. */
    char errCodeMsg[64] = {0};
    if (error->code > 0) {
        if (error->line > 0) {
            snprintf(errCodeMsg, sizeof(errCodeMsg), "[%u:%u]YAS-%05d ", error->line, error->column, error->code);
        } else {
            snprintf(errCodeMsg, sizeof(errCodeMsg), "YAS-%05d ", error->code);
        }
    }

    PyObject *pyErrCodeMsg = PyUnicode_Decode(errCodeMsg, strlen(errCodeMsg), NULL, NULL);
    if (!pyErrCodeMsg) {
        return NULL;
    }

    PyObject *pyErrorMsg = PyUnicode_Concat(pyErrCodeMsg, error->message);
    if (!pyErrorMsg) {
        Py_DECREF(pyErrCodeMsg);  /* ERR-001: pyErrorMsg is NULL; release the non-NULL one */
        return NULL;
    }

    Py_DECREF(pyErrCodeMsg);
    return pyErrorMsg;
}

static PyMethodDef anpErrorMethods[] = {
        { "__reduce__", (PyCFunction) anpErrorReduce, METH_NOARGS },
        { NULL, NULL }
};

static PyMemberDef anpErrorMembers[] = {
        { "code",     T_UINT,   offsetof(AnpError, code),    READONLY },
        { "line",     T_UINT,   offsetof(AnpError, line),    READONLY },
        { "column",   T_UINT,   offsetof(AnpError, column),  READONLY },
        { "message",  T_OBJECT, offsetof(AnpError, message), READONLY },
        { NULL }
};

PyTypeObject anpPyTypeError = {
        PyVarObject_HEAD_INIT(NULL, 0)
        .tp_name = "yaspy._Error",
        .tp_basicsize = sizeof(AnpError),
        .tp_dealloc = (destructor) anpErrorFree,
        .tp_str = (reprfunc) anpErrorStr,
        .tp_flags = Py_TPFLAGS_DEFAULT,
        .tp_methods = anpErrorMethods,
        .tp_members = anpErrorMembers,
        .tp_new = anpErrorNew
};

YapiResult anpRegisterException(PyObject *module)
{
    PyType_Ready(&anpPyTypeError);

    // create exception object and add it to the dictionary
    if (anpModuleSetException(module, &anpErrorException,
                              "Error", NULL) < 0) {
        return YAPI_ERROR;
    }
    if (anpModuleSetException(module, &anpWarningException,
                              "Warning", NULL) < 0) {
        return YAPI_ERROR;
    }
    if (anpModuleSetException(module, &anpInterfaceErrorException,
                              "InterfaceError", anpErrorException) < 0) {
        return YAPI_ERROR;
    }
    if (anpModuleSetException(module, &anpDatabaseErrorException,
                              "DatabaseError", anpErrorException) < 0) {
        return YAPI_ERROR;
    }
    if (anpModuleSetException(module, &anpInternalErrorException,
                              "InternalError", anpDatabaseErrorException) < 0) {
        return YAPI_ERROR;
    }
    if (anpModuleSetException(module, &anpOperationalErrorException,
                              "OperationalError", anpDatabaseErrorException) < 0) {
        return YAPI_ERROR;
    }
    if (anpModuleSetException(module, &anpProgrammingErrorException,
                              "ProgrammingError", anpDatabaseErrorException) < 0) {
        return YAPI_ERROR;
    }
    if (anpModuleSetException(module, &anpIntegrityErrorException,
                              "IntegrityError", anpDatabaseErrorException) < 0) {
        return YAPI_ERROR;
    }
    if (anpModuleSetException(module, &anpDataErrorException,
                              "DataError", anpDatabaseErrorException) < 0) {
        return YAPI_ERROR;
    }
    if (anpModuleSetException(module, &anpNotSupportedException,
                              "NotSupportedError", anpDatabaseErrorException) < 0) {
        return YAPI_ERROR;
    }

    Py_INCREF(&anpPyTypeError);
    if (PyModule_AddObject(module, "_Error", (PyObject*) &anpPyTypeError) < 0) {
        return YAPI_ERROR;
    }

    return YAPI_SUCCESS;
}

int anpRaiseExceptionFromInfo(YapiErrorInfo* info)
{
    PyObject *exceptionType;
    AnpError *error;

    error = anpExceptionNewFromInfo(info);
    if (error == NULL) {
        return -1;
    }
    exceptionType = anpDatabaseErrorException;
    PyErr_SetObject(exceptionType, (PyObject*) error);
    Py_DECREF(error);
    return -1;
}

int anpRaiseAndReturnIntException(void)
{
    YapiErrorInfo info;

    yapiGetLastError(&info);
    return anpRaiseExceptionFromInfo(&info);
}

static AnpError *anpErrorNewFromString(const char *message)
{
    AnpError* error;

    error = (AnpError*)anpPyTypeError.tp_alloc(&anpPyTypeError, 0);
    if (!error) {
        return NULL;
    }
    error->message = PyUnicode_DecodeASCII(message, strlen(message), NULL);
    if (!error->message) {
        Py_DECREF(error);
        return NULL;
    }

    return error;
}

PyObject *anpRaiseExceptionFromString(PyObject *exceptionType,
                                  const char *message)
{
    AnpError *error;

    error = anpErrorNewFromString(message);
    if (error == NULL) {
        return NULL;
    }
    PyErr_SetObject(exceptionType, (PyObject*) error);
    Py_DECREF(error);
    return NULL;
}

PyObject *anpRaiseAndReturnNullException(void)
{
    anpRaiseAndReturnIntException();
    return NULL;
}

AnpError *anpExceptionNewFromInfo(YapiErrorInfo* info)
{
    AnpError* error;

    // create error object and initialize it
    error = (AnpError*)anpPyTypeError.tp_alloc(&anpPyTypeError, 0);
    if (!error) {
        return NULL;
    }
    error->code = info->errCode;
    error->line = info->pos->line;
    error->column = info->pos->column;

    // create message
    error->message = PyUnicode_Decode(info->message, strlen(info->message), NULL, NULL);
    if (!error->message) {
        Py_DECREF(error);
        return NULL;
    }

    error->sqlStat = PyUnicode_Decode(info->sqlState, strlen(info->sqlState), NULL, NULL);
    if (!error->sqlStat) {
        /* ERR-003: error->sqlStat is NULL here; never Py_DECREF(NULL). The
         * error's tp_dealloc (anpErrorFree) will clear message + sqlStat. */
        Py_DECREF(error);
        return NULL;
    }

    return error;
}


