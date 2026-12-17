#include "anp_var.h"
#include "datetime.h"
#include "anp_exception.h"
#include "anp_number_as.h"
// #include "yacapi.h"

PyTypeObject *anpPyTypeDate;
PyTypeObject *anpPyTypeDateTime;
PyTypeObject *anpPyTypeTime;
PyTypeObject *anpPyTypeTimeDelta;
PyTypeObject *anpPyTypeDecimal;
PyTypeObject *anpPyTypeArray;

bool anpVarIsLobType(AnpVar* var) {
    if (var->transType == YAPI_TYPE_CLOB || var->transType == YAPI_TYPE_BLOB || var->transType == YAPI_TYPE_NCLOB ||
        var->transType == YAPI_TYPE_JSON) {
        return true;
    }

    return false;
}

static void anpVarFree(AnpVar *var)
{
    if (var->data) {
        if (anpVarIsLobType(var)) {
            for (uint32_t i = 0; i < var->elements; i++) {
                YapiLobLocator* loc = *(YapiLobLocator**)(var->data + i * sizeof(YapiLobLocator*));
                if (var->isLobTemporary && var->connection && var->connection->hConn && loc) {
                    (void)yapiLobFreeTemporary(var->connection->hConn, loc);
                }
                (void)yapiLobDescFree(loc, var->transType);
            }
            Py_CLEAR(var->typeData.lobCacheObj);
        } else if (var->dbType == YAPI_TYPE_VECTOR) {
            // Free YapiVector objects for VECTOR type
            for (uint32_t i = 0; i < var->elements; i++) {
                YapiVector** vectorSlot = (YapiVector**)(var->data + i * sizeof(YapiVector*));
                YapiVector* vector = *vectorSlot;
                if (vector != NULL) {
                    yapiDescFree2(anpEnv, vector, YAPI_DESC_VECTOR);
                    *vectorSlot = NULL;
                }
            }
            // Use memset to set all pointers to NULL to prevent double free
            memset(var->data, 0, var->bufferSize);
        }
        PyMem_Free(var->data);
    }
    if (var->indicator) {
        PyMem_Free(var->indicator);
    }
    Py_CLEAR(var->connection);
    Py_TYPE(var)->tp_free((PyObject*) var);
}

static PyObject * anpVarRepr(AnpVar *var)
{
    // temp support
    if (var == NULL) {
        return NULL;
    }

    return PyUnicode_FromFormat("<yaspy.Var type %d value>", var->dbType);
}

static PyObject * anpVarGetType(AnpVar *var, void *unused)
{
    return PyLong_FromLong(var->dbType);
}

static PyObject* yaspyVarGetValues(AnpVar *var, void *unused)
{
    // temporarily only return one value
    PyObject *values = PyList_New(1);
    if (values == NULL) {
        return NULL;
    }

    PyObject *singleValue = anpVarGetSingleValue(var->connection->hConn, var, 0);
    if (singleValue == NULL) {
        Py_DECREF(values);
        return NULL;
    }
    PyList_SET_ITEM(values, 0, singleValue);

    return values;
}

static PyObject* anpVarGetElementCount(AnpVar* var)
{
    return PyLong_FromLong(var->elements);
}

static PyObject* yaspyVarSetValue(AnpVar* var, PyObject *args)
{
    PyObject *value;
    uint32_t pos = 0;

    if (!PyArg_ParseTuple(args, "O|i", &value, &pos)) {
        return NULL;
    }

    if (pos >= var->elements) {
        PyObject* errMsg = PyUnicode_FromString("set value index out of range");
        PyErr_SetObject(PyExc_IndexError, errMsg);
        Py_DECREF(errMsg);
        return NULL;
    }

    if (anpVarSetValue(var->connection->hConn, var, pos, value) < 0) {
        return NULL;
    }

    switch (var->dbType) {
        case YAPI_TYPE_BIGINT: {
            int overflow = 0;
            PyLong_AsLongLongAndOverflow(value, &overflow);
            if (overflow) {
                var->size = anpGetSize(value);
                var->dbType = YAPI_TYPE_VARCHAR;
            }
            break;
        }
        case YAPI_TYPE_NUMBER:
        case YAPI_TYPE_ROWID:
        case YAPI_TYPE_JSON:
        case YAPI_TYPE_YM_INTERVAL:
            var->dbType = YAPI_TYPE_VARCHAR;
            var->size = anpGetSize(value);
            break;
        case YAPI_TYPE_BIT:
            var->dbType = YAPI_TYPE_BIGINT;
            var->size = anpGetSize(value);
            break;
        default:
            break;
    }


    var->bindDir = YAPI_PARAM_INPUT;
    Py_INCREF(var);
    return (PyObject*)var;
}

static PyObject* yaspyVarGetValue(AnpVar* var, PyObject* args, PyObject* keywordArgs)
{
    static char *keywordList[] = { "pos", NULL };
    uint32_t pos = 0;

    if (!PyArg_ParseTupleAndKeywords(args, keywordArgs, "|i", keywordList, &pos)) {
        return NULL;
    }
    if (pos >= var->elements) {
        PyObject* errMsg = PyUnicode_FromString("get value index out of range");
        PyErr_SetObject(PyExc_IndexError, errMsg);
        Py_DECREF(errMsg);
        return NULL;
    }
    return anpVarGetSingleValue(var->connection->hConn, var, pos);
}

static PyObject* yaspyVarFree(AnpVar* var)
{
    /* Original semantics: the first cleanup failure is the reported one.
     * Keep draining the remaining elements (best effort, same as before),
     * then raise once (instead of the old code, which set an exception on
     * the first failure but still returned None (leaving it pending). */
    int errCode = 0;
    bool hasError = false;
    if (var->data) {
        if (anpVarIsLobType(var)) {
            for (uint32_t i = 0; i < var->elements; i++) {
                YapiLobLocator** loc = (YapiLobLocator**)(var->data + i * sizeof(YapiLobLocator*));
                YapiResult r;
                if (var->isLobTemporary && var->connection && var->connection->hConn && loc) {
                    r = yapiLobFreeTemporary(var->connection->hConn, *loc);
                    if (r != YAPI_SUCCESS && !hasError) {
                        errCode = (int)r;
                        hasError = true;
                    }
                }
                r = yapiLobDescFree(*loc, var->transType);
                if (r != YAPI_SUCCESS && !hasError) {
                    errCode = (int)r;
                    hasError = true;
                }
            }
        } else if (var->dbType == YAPI_TYPE_VECTOR) {
            // Free YapiVector objects for VECTOR type
            for (uint32_t i = 0; i < var->elements; i++) {
                YapiVector** vectorSlot = (YapiVector**)(var->data + i * sizeof(YapiVector*));
                YapiVector* vector = *vectorSlot;
                if (vector != NULL) {
                    yapiDescFree2(anpEnv, vector, YAPI_DESC_VECTOR);
                    *vectorSlot = NULL;
                }
            }
            // Use memset to set all pointers to NULL to prevent double free
            memset(var->data, 0, var->bufferSize);
        }
        PyMem_Free(var->data);
        var->data = NULL;
    }
    if (hasError) {
        char msg[160];
        snprintf(msg, sizeof(msg), "LOB cleanup failed (error code %d)", errCode);
        return anpRaiseExceptionFromString(anpDatabaseErrorException, msg);
    }
    Py_RETURN_NONE;
}

static PyGetSetDef anpCalcMembers[] = {
    { "actual_elements", (getter) anpVarGetElementCount, 0, 0, 0 },
    { "actualElements", (getter) anpVarGetElementCount, 0, 0, 0 },
    { "type",           (getter)anpVarGetType,                   0, 0, 0 },
    { "values",         (getter)yaspyVarGetValues,               0, 0, 0 },
    { NULL }
};

static PyMethodDef anpVarMethods[] = {
    { "setvalue" , (PyCFunction) yaspyVarSetValue, METH_VARARGS },
    { "getvalue" , (PyCFunction) yaspyVarGetValue, METH_VARARGS | METH_KEYWORDS },
    { "free" , (PyCFunction) yaspyVarFree, METH_NOARGS },
    { NULL }
};

PyTypeObject anchorPyTypeVar = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name = "yaspy.Var",
    .tp_basicsize = sizeof(AnpVar),
    .tp_dealloc = (destructor)anpVarFree,
    .tp_repr = (reprfunc)anpVarRepr,
    .tp_flags = Py_TPFLAGS_DEFAULT,
    .tp_methods = anpVarMethods,
    .tp_getset = anpCalcMembers
};


static PyTypeObject * anpPyTypeJsonDumps;
static PyTypeObject * anpPyTypeJsonLoads;

YapiResult anpInitJson()
{
    PyObject *module;

    module = PyImport_ImportModule("json");
    if (module == NULL) {
        return YAPI_ERROR;
    }
    anpPyTypeJsonDumps = (PyTypeObject*) PyObject_GetAttrString(module, "dumps");
    if (anpPyTypeJsonDumps == NULL) {
        Py_DECREF(module);
        return YAPI_ERROR;
    }
    anpPyTypeJsonLoads = (PyTypeObject*) PyObject_GetAttrString(module, "loads");
    if (anpPyTypeJsonLoads == NULL) {
        Py_DECREF(module);
        return YAPI_ERROR;
    }
    Py_DECREF(module);
    return YAPI_SUCCESS;
}

YapiResult anpInitDecimal()
{
    PyObject *module;

    PyDateTime_IMPORT;
    if (PyErr_Occurred()) {
        return YAPI_ERROR;
    }
    anpPyTypeDate = PyDateTimeAPI->DateType;
    anpPyTypeDateTime = PyDateTimeAPI->DateTimeType;
    anpPyTypeTime = PyDateTimeAPI->TimeType;
    anpPyTypeTimeDelta = PyDateTimeAPI->DeltaType;

    module = PyImport_ImportModule("decimal");
    if (module == NULL) {
        return YAPI_ERROR;
    }
    anpPyTypeDecimal = (PyTypeObject*) PyObject_GetAttrString(module, "Decimal");
    Py_DECREF(module);
    if (anpPyTypeDecimal == NULL) {
        return YAPI_ERROR;
    }
    return YAPI_SUCCESS;
}

YapiResult anpInitArray()
{
    PyObject *module;

    module = PyImport_ImportModule("array");
    if (module == NULL) {
        return YAPI_ERROR;
    }

    anpPyTypeArray = (PyTypeObject*) PyObject_GetAttrString(module, "array");
    Py_DECREF(module);

    if (anpPyTypeArray == NULL) {
        return YAPI_ERROR;
    }

    return YAPI_SUCCESS;
}

YapiResult anpRegisteVarObject(PyObject* module)
{
    PyType_Ready(&anchorPyTypeVar);

    Py_INCREF(&anchorPyTypeVar);
    if (PyModule_AddObject(module, "Var", (PyObject*) &anchorPyTypeVar) < 0) {
        return YAPI_ERROR;
    }
    return YAPI_SUCCESS;
}

bool anpVarIsNativeNumericType(YapiType type)
{
    return (type >= YAPI_TYPE_TINYINT && type <= YAPI_TYPE_UBIGINT) ||
           type == YAPI_TYPE_FLOAT || type == YAPI_TYPE_DOUBLE;
}

// VAR-004: single cleanup exit for anpNewVar LOB allocation failure. Frees the
// descriptors already stored in var->data (elements 0..allocCount-1) plus the
// in-flight locator (curLoc, if any), then the packed buffer, then the var object
// (tp_dealloc releases the connection reference). var->data is NULLed first so
// tp_dealloc does not double-free the descriptor slots.
static void anpVarLobFailureFree(AnpVar* var, uint32_t allocCount, YapiLobLocator* curLoc)
{
    YapiConnect* conn = (YapiConnect*)var->connection->hConn;
    for (uint32_t i = 0; i < allocCount; i++) {
        YapiLobLocator* loc = *(YapiLobLocator**)(var->data + i * sizeof(YapiLobLocator*));
        if (loc == NULL) {
            continue;
        }
        if (conn != NULL && var->isLobTemporary) {
            (void)yapiLobFreeTemporary(conn, loc);
        }
        (void)yapiLobDescFree(loc, var->transType);
    }
    if (curLoc != NULL) {
        (void)yapiLobDescFree(curLoc, var->transType);
    }
    PyMem_Free(var->data);
    var->data = NULL;
    Py_DECREF(var);
}

AnpVar* anpNewVar(AnpCursor* cursor, VarAssist *assist)
{
    AnpVar* var = (AnpVar*) anchorPyTypeVar.tp_alloc(&anchorPyTypeVar, 0);
    if (var == NULL) {
        return NULL;
    }

    Py_INCREF(cursor->connection);
    var->connection = cursor->connection;
    var->bindDir = 0;
    if (assist->bindIn) {
        var->bindDir = YAPI_PARAM_INPUT;
    }

    YapiType type = assist->type;
    Py_ssize_t size = assist->size;

    if (assist->bindIn &&
        cursor->connection->useNativeType && anpVarIsNativeNumericType(type)) {
        type = YAPI_TYPE_NUMBER;
        size = sizeof(YapiNumber);
    }

    // for executemany, char/varchar allocated size is max
    if ((assist->numElements > 1) && assist->bindIn && (size <= CONVERT_TO_LOB_SIZE)) {
        // for lob type, use buffer stream upload if the size not exceeds the limitit
        if (type == YAPI_TYPE_BLOB || type == YAPI_TYPE_CLOB || type == YAPI_TYPE_NCLOB || type == YAPI_TYPE_JSON) {
            type = YAPI_TYPE_VARCHAR;
        }
        if (((type >= YAPI_TYPE_CHAR) && (type <= YAPI_TYPE_NVARCHAR)) || (type == YAPI_TYPE_BINARY)) {
            size = (Py_ssize_t) CONVERT_TO_LOB_SIZE;
        }
    }
    var->dataOffset = 0;

    var->size = size;
    var->elements = (uint32_t)assist->numElements;
    var->isArray = assist->isArray;
    var->bufferSize = var->size * var->elements;
    var->dbType = type;
    var->isLobTemporary = false;
    var->typeData.lobCacheObj = NULL;
    if(type == YAPI_TYPE_NUMBER || type == YAPI_TYPE_NUMBER_FLOAT || type == YAPI_TYPE_BIT || type == YAPI_TYPE_ROWID || 
        type == YAPI_TYPE_YM_INTERVAL || type == YAPI_TYPE_JSON) {
        var->transType = YAPI_TYPE_VARCHAR;
    } else {
        var->transType = type;
    }

    if (assist->bindIn && (size > CONVERT_TO_LOB_SIZE)) {
        if (type == YAPI_TYPE_CHAR || type == YAPI_TYPE_VARCHAR) {
            var->transType = YAPI_TYPE_CLOB;
            var->dbType = YAPI_TYPE_CLOB;
        } else if(type == YAPI_TYPE_BINARY) {
            var->transType = YAPI_TYPE_BLOB;
            var->dbType = YAPI_TYPE_BLOB;
        }
    }
    
    if (anpVarIsLobType(var)) {
        var->size = -1;
        var->bufferSize = sizeof(YapiLobLocator*) * var->elements;
        var->data = PyMem_Malloc(var->bufferSize);
        if (var->data == NULL) {
            Py_DECREF(var);
            return (AnpVar*)PyErr_NoMemory();
        }

        memset(var->data, 0, var->bufferSize);

        YapiLobLocator* loc;
        for (uint32_t i = 0; i < var->elements; i++) {
            if (yapiLobDescAlloc((YapiConnect*)var->connection->hConn, var->transType, (void**)&loc) != YAPI_SUCCESS) {
                anpVarLobFailureFree(var, i, NULL);
                return (AnpVar*)anpRaiseAndReturnNullException();
            }
            if (!assist->isQueryColumn) {
                if (yapiLobCreateTemporary((YapiConnect*)var->connection->hConn, loc) != YAPI_SUCCESS) {
                    anpVarLobFailureFree(var, i, loc);
                    return (AnpVar*)anpRaiseAndReturnNullException();
                }
                var->isLobTemporary = true;
            }
            memcpy(var->data + i * sizeof(YapiLobLocator*), &loc, sizeof(YapiLobLocator*));
        }
    } else if (var->dbType == YAPI_TYPE_VECTOR) {
        // For VECTOR type, we store pointers to YapiVector objects
        var->size = sizeof(YapiVector*);
        var->bufferSize = var->size * var->elements;
        var->data = PyMem_Malloc(var->bufferSize);
        if (var->data == NULL) {
            Py_DECREF(var);
            return (AnpVar*)PyErr_NoMemory();
        }

        memset(var->data, 0, var->bufferSize);
        // Initialize vector format to a default value
        var->typeData.vectorFormat = YAPI_VECTOR_FORMAT_FLEX;

        // Allocate YapiVector objects for each element
        for (uint32_t i = 0; i < var->elements; i++) {
            YapiVector* vector = NULL;
            if (yapiDescAlloc2(anpEnv, (void**)&vector, YAPI_DESC_VECTOR) != YAPI_SUCCESS) {
                Py_DECREF(var);
                return (AnpVar*)anpRaiseAndReturnNullException();
            }
            // Store the vector pointer in data
            *((YapiVector**)(var->data + i * sizeof(YapiVector*))) = vector;
        }
    } else {
        var->data = PyMem_Malloc(var->bufferSize);
        if (var->data == NULL) {
            Py_DECREF(var);
            return (AnpVar*)PyErr_NoMemory();
        }
    }

    var->indicator = PyMem_Malloc(var->elements * sizeof(uint32_t));
    if (var->indicator == NULL) {
        Py_DECREF(var);
        return (AnpVar*)PyErr_NoMemory();
    }

    return var;
}

bool anpCheckVar(PyObject* object)
{
    return (Py_TYPE(object) == &anchorPyTypeVar);
}

static PyObject* anpGetLobData(YapiConnect* hConn, YapiType type, char* data)
{
    YapiLobLocator* loc = (YapiLobLocator*)data;
    char readBuf[LOB_BUFFER_SIZE];
    uint64_t length = LOB_BUFFER_SIZE;
    PyObject* byteArray = PyByteArray_FromStringAndSize(NULL, 0);
    if (!byteArray) {
        PyErr_SetString(PyExc_RuntimeError, "Failed to create bytearray");
        return NULL;
    }

    while (length > 0) {
        if (yapiLobRead(hConn, loc, &length, (uint8_t*)readBuf, LOB_BUFFER_SIZE) != YAPI_SUCCESS) {
            Py_DECREF(byteArray);
            return anpRaiseAndReturnNullException();
        }
        uint64_t origSize = PyByteArray_Size(byteArray);
        uint64_t newSize = origSize + length;

        if (PyByteArray_Resize(byteArray, newSize) < 0) {
            Py_DECREF(byteArray);
            PyErr_SetString(PyExc_RuntimeError, "Failed to resize bytearray");
            return NULL;
        }

        char* byteArrayBuf = PyByteArray_AsString(byteArray);
        if (!byteArrayBuf) {
            Py_DECREF(byteArray);
            PyErr_SetString(PyExc_RuntimeError, "Failed to get bytearray buffer");
            return NULL;
        }

        memcpy(byteArrayBuf + origSize, readBuf, length);
    }

    PyObject* var = NULL;
    char* dataBuf = PyByteArray_AsString(byteArray);
    size_t size = PyByteArray_Size(byteArray);
    if (type == YAPI_TYPE_BLOB) {
        var = PyBytes_FromStringAndSize(dataBuf, size);
        Py_DECREF(byteArray);
    } else {
        var = PyUnicode_FromString(dataBuf);
        if (var == NULL) {
            // non-UTF-8 content: safe raw-bytes repr fallback using dataBuf
            // (the byte-array buffer), not the LOB locator; do not touch
            // dataBuf after byteArray is released.
            PyErr_Clear();
            PyObject* bytesObj = PyBytes_FromStringAndSize(dataBuf, size);
            if (bytesObj == NULL) {
                Py_DECREF(byteArray);
                return NULL;
            }
            PyObject* reprStr = PyObject_Repr(bytesObj);
            Py_DECREF(bytesObj);
            Py_DECREF(byteArray);
            return reprStr;
        }
        Py_DECREF(byteArray);
    }

    return var;
}

static PyObject* anpVarToPyDelta(char* data)
{
    int dsDays;
    int dsHours;
    int dsMinutes;
    int dsSeconds;
    int dsMicroSecs;

    YapiDSInterval dsInterval = *(YapiDSInterval*)data;
    if (yapiDSIntervalGetDaySecond(dsInterval, &dsDays, &dsHours, &dsMinutes, &dsSeconds, &dsMicroSecs) != YAPI_SUCCESS) {
        return anpRaiseAndReturnNullException();
    }

    dsSeconds = dsHours * 60 * 60 + dsMinutes * 60 + dsSeconds;
    return PyDelta_FromDSU(dsDays, dsSeconds, dsMicroSecs);
}

static PyObject* anpVarToPyVector(AnpVar* var, YapiVector* vector)
{
    // Get vector info - use size directly from YapiVector
    uint16_t dim = 0;
    uint32_t arrayLen = vector->size;
    
    // Check if vector format is valid, if not, get it from the vector
    if (var->typeData.vectorFormat != YAPI_VECTOR_FORMAT_FLOAT32 &&
        var->typeData.vectorFormat != YAPI_VECTOR_FORMAT_FLOAT64) {
        // Invalid format, get it from the vector
        if (yapiVectorGetFormat(vector, &var->typeData.vectorFormat) != YAPI_SUCCESS) {
            return anpRaiseAndReturnNullException();
        }
    }
    
    // Allocate buffer for array data
    uint8_t* arrayBuffer = (uint8_t*)PyMem_Malloc(arrayLen);
    if (!arrayBuffer) {
        return PyErr_NoMemory();
    }
    
    // Convert vector to array using the format stored in var
    if (yapiVectorToArray(vector, var->typeData.vectorFormat, &dim, arrayBuffer, &arrayLen, 0) != YAPI_SUCCESS) {
        PyMem_Free(arrayBuffer);
        return anpRaiseAndReturnNullException();
    }
    
    // Create Python array based on format stored in var
    const char* typecode;
    switch (var->typeData.vectorFormat) {
        case YAPI_VECTOR_FORMAT_FLOAT32:
            typecode = "f";  // float32
            break;
        case YAPI_VECTOR_FORMAT_FLOAT64:
            typecode = "d";  // float64
            break;
        default:
            PyMem_Free(arrayBuffer);
            return anpRaiseExceptionFromString(anpNotSupportedException, "Unsupported vector format");
    }
    
    // Create array constructor args
    PyObject* arrayArgs = Py_BuildValue("(s)", typecode);
    if (!arrayArgs) {
        PyMem_Free(arrayBuffer);
        return NULL;
    }
    
    // Create array object
    PyObject* arrayObj = PyObject_CallObject((PyObject*)anpPyTypeArray, arrayArgs);
    Py_DECREF(arrayArgs);
    
    if (!arrayObj) {
        PyMem_Free(arrayBuffer);
        return NULL;
    }
    
    // Set array data from buffer
    PyObject* fromBytesFunc = PyObject_GetAttrString(arrayObj, "frombytes");
    if (!fromBytesFunc) {
        Py_DECREF(arrayObj);
        PyMem_Free(arrayBuffer);
        return NULL;
    }
    
    PyObject* bufferBytes = PyBytes_FromStringAndSize((char*)arrayBuffer, arrayLen);
    if (!bufferBytes) {
        Py_DECREF(fromBytesFunc);
        Py_DECREF(arrayObj);
        PyMem_Free(arrayBuffer);
        return NULL;
    }
    
    PyObject* callResult = PyObject_CallFunctionObjArgs(fromBytesFunc, bufferBytes, NULL);
    Py_DECREF(bufferBytes);
    Py_DECREF(fromBytesFunc);
    
    if (!callResult) {
        Py_DECREF(arrayObj);
        PyMem_Free(arrayBuffer);
        return NULL;
    }
    
    Py_DECREF(callResult);
    PyMem_Free(arrayBuffer);
    return arrayObj;
}

static PyObject *anpVarToPython(YapiConnect* hConn, AnpVar* var, uint32_t pos)
{
    char message[120];
    PyObject* result;
    YapiDate *date;
    YapiShortTime* time;
    YapiTimestamp *timestamp;
    YapiDateStruct ds;
    
    YapiType type = var->dbType;
    char* data =  var->data + pos * var->size;

    switch (type) {
        case YAPI_TYPE_BOOL:
            result = PyBool_FromLong(*(int8_t*)data);
            break;
        case YAPI_TYPE_TINYINT:
            result = PyLong_FromLong(*(int8_t*)data);
            break;
        case YAPI_TYPE_SMALLINT:
            result = PyLong_FromLong(*(int16_t*)data);
            break;
        case YAPI_TYPE_INTEGER:
            result =  PyLong_FromLong(*(int32_t*)data);
            break;
        case YAPI_TYPE_BIGINT:
            result =  PyLong_FromLongLong(*(int64_t*)data);
            break;
        case YAPI_TYPE_FLOAT:
            result =  PyFloat_FromDouble(*(float *)data);
            break;
        case YAPI_TYPE_DOUBLE:
            result =  PyFloat_FromDouble(*(double *)data);
            break;
        case YAPI_TYPE_NUMBER:
        case YAPI_TYPE_NUMBER_FLOAT: {
            AnpNumberAs mode = ANP_NUMBER_AS_DECIMAL;
            if (var->connection != NULL) {
                mode = var->connection->numberAs;
            }
            result = anpConvertNumberText(mode, data);
            break;
        }
        case YAPI_TYPE_DATE:
            date = (YapiDate *)data;
            if (yapiGetDateStruct(*date, &ds) != YAPI_SUCCESS) {
                return anpRaiseAndReturnNullException();
            }
            result = PyDateTime_FromDateAndTime(ds.year, ds.month, ds.day, ds.hour, ds.minute, ds.second, ds.fraction);
            break;
        case YAPI_TYPE_SHORTTIME:
            time = (YapiShortTime *)data;
            if (yapiGetDateStruct(*time, &ds) != YAPI_SUCCESS) {
                return anpRaiseAndReturnNullException();
            }
            result = PyTime_FromTime(ds.hour, ds.minute, ds.second, ds.fraction);
            break;
        case YAPI_TYPE_TIMESTAMP:
        case YAPI_TYPE_TIMESTAMP_TZ:
        case YAPI_TYPE_TIMESTAMP_LTZ:
            timestamp = (YapiTimestamp*)data;
            if (yapiGetDateStruct(timestamp->stamp, &ds) != YAPI_SUCCESS) {
                return anpRaiseAndReturnNullException();
            }
            result =  PyDateTime_FromDateAndTime(ds.year, ds.month, ds.day, ds.hour, ds.minute, ds.second, ds.fraction);
            break;
 
        case YAPI_TYPE_CHAR:
        case YAPI_TYPE_ROWID:
        case YAPI_TYPE_BIT:
        case YAPI_TYPE_YM_INTERVAL:
            /* Client charset is UTF-8; use indicator length (do not scan for '\0'). */
            result = PyUnicode_DecodeUTF8(data, (Py_ssize_t)var->indicator[pos], "strict");
            break;

        case YAPI_TYPE_VARCHAR:
            /* NUMBER transported as text and real varchar columns are returned
             * as-is (the server's original text). No client-side normalization
             * per the t144 product decision. */
            result = PyUnicode_DecodeUTF8(data, (Py_ssize_t)var->indicator[pos], "strict");
            break;

        case YAPI_TYPE_NCHAR:
        case YAPI_TYPE_NVARCHAR:
            /* National character types use UTF-16LE in the client buffer. */
            result = PyUnicode_Decode(data, (Py_ssize_t)var->indicator[pos], "utf-16-le", "strict");
            break;

        case YAPI_TYPE_DS_INTERVAL:
            result = anpVarToPyDelta(data);
            break;

        case YAPI_TYPE_BINARY:
            result = PyBytes_FromStringAndSize(data, (Py_ssize_t)var->indicator[pos]);
            break;

        case YAPI_TYPE_CLOB:
        case YAPI_TYPE_BLOB:
        case YAPI_TYPE_NCLOB:
            if (var->typeData.lobCacheObj != NULL) {
                Py_INCREF(var->typeData.lobCacheObj);
                result = var->typeData.lobCacheObj;
                break;
            }
            var->typeData.lobCacheObj = anpGetLobData(hConn, type, (char*)*((YapiLobLocator**)data));
            if (var->typeData.lobCacheObj == NULL) {
                return NULL;
            }
            Py_INCREF(var->typeData.lobCacheObj);
            result = var->typeData.lobCacheObj;
            break;
        case YAPI_TYPE_JSON: {
            PyObject* jsonStr = PyUnicode_FromString(data);
            PyObject* args = Py_BuildValue("(O)", jsonStr);
            if (!args) {
                Py_DECREF(jsonStr);
                result = anpRaiseExceptionFromString(anpProgrammingErrorException, "prepare json loads args failed");
                break;
            }
            result = PyObject_CallObject((PyObject*)anpPyTypeJsonLoads, args);
            if (!result) {
                Py_DECREF(jsonStr);
                Py_DECREF(args);
                PyErr_Print();
                result = anpRaiseExceptionFromString(anpProgrammingErrorException, "json loads failed");
                break;
            }
            Py_DECREF(jsonStr);
            Py_DECREF(args);
            break;
        }
        case YAPI_TYPE_VECTOR: {
            YapiVector* vector = *((YapiVector**)data);
            result = anpVarToPyVector(var, vector);
            break;
        }
        default:
            snprintf(message, 120, "not support type %d", type);
            result = anpRaiseExceptionFromString(anpNotSupportedException, message);
            break;
    }
    return result;
}

PyObject* anpVarGetSingleValue(YapiConnect* hConn, AnpVar* var, uint32_t pos)
{
    if (pos > 1) {
        return anpRaiseExceptionFromString(anpNotSupportedException, "AnpVar not support multi value");
    }
    if (var->indicator[pos] == YAPI_NULL_DATA) {
        Py_RETURN_NONE;
    }
    return anpVarToPython(hConn, var, pos);
}

// anpBindPrepareBatchNumberVar - repack a batch of native numeric rows into one
// YAPI_TYPE_NUMBER var before binding.
//
// Why repack into NUMBER (two triggers):
//   - When useNativeType is on and dbType is a native numeric type
//     (TINYINT..UBIGINT/FLOAT/DOUBLE), a uniform 20-byte NUMBER layout avoids
//     writing different widths (int 8B / float 4B) into one contiguous buffer,
//     and avoids DOUBLE->VARCHAR re-encoding that would emit scientific notation.
//   - Small integers (TINYINT..INTEGER) are likewise packed as NUMBER so every
//     row is fixed-size and the server parses them uniformly as NUMBER.
//
// cursor->numberBindVariables keeps the repacked vars alive: each numberVar is
// appended to this list and is owned by it (released together when the cursor is
// freed in anpCursorFree). The returned pointer belongs to that list, not to the
// caller.
//
// Returns: the var to bind (the original var when no repacking is needed, the
// repacked numberVar otherwise); NULL on failure with an exception set.
static AnpVar* anpBindPrepareBatchNumberVar(AnpCursor* cursor, AnpVar* var)
{
    bool needsNativeNumberBuffer = cursor->connection->useNativeType &&
                                   anpVarIsNativeNumericType(var->dbType);
    bool needsPackedSmallIntegerBuffer = var->dbType >= YAPI_TYPE_TINYINT &&
                                        var->dbType <= YAPI_TYPE_INTEGER;
    if (!(cursor->batchSize > 0 && var->bindDir == YAPI_PARAM_INPUT &&
          (needsNativeNumberBuffer || needsPackedSmallIntegerBuffer))) {
        return var;
    }
    if (var->elements < cursor->batchSize) {
        PyErr_SetString(PyExc_ValueError, "input Var arraysize is smaller than batch size");
        return NULL;
    }
    VarAssist assist = {.numElements = cursor->batchSize, .size = sizeof(YapiNumber),
                        .type = YAPI_TYPE_NUMBER, .isArray = false, .bindIn = true};
    AnpVar *numberVar = anpNewVar(cursor, &assist);
    if (numberVar == NULL) {
        return NULL;
    }
    if (cursor->numberBindVariables == NULL) {
        cursor->numberBindVariables = PyList_New(0);
    }
    if (cursor->numberBindVariables == NULL ||
        PyList_Append(cursor->numberBindVariables, (PyObject*)numberVar) < 0) {
        Py_DECREF(numberVar);
        return NULL;
    }
    Py_DECREF(numberVar);
    for (uint32_t i = 0; i < cursor->batchSize; i++) {
        PyObject *value;
        char *data = var->data + i * var->size;
        if (var->indicator[i] == YAPI_NULL_DATA) {
            value = Py_None;
            Py_INCREF(value);
        } else {
            switch (var->dbType) {
                case YAPI_TYPE_TINYINT: value = PyLong_FromLong(*(int8_t*)data); break;
                case YAPI_TYPE_SMALLINT: value = PyLong_FromLong(*(int16_t*)data); break;
                case YAPI_TYPE_INTEGER: value = PyLong_FromLong(*(int32_t*)data); break;
                case YAPI_TYPE_BIGINT: value = PyLong_FromLongLong(*(int64_t*)data); break;
                case YAPI_TYPE_UTINYINT: value = PyLong_FromUnsignedLong(*(uint8_t*)data); break;
                case YAPI_TYPE_USMALLINT: value = PyLong_FromUnsignedLong(*(uint16_t*)data); break;
                case YAPI_TYPE_UINTEGER: value = PyLong_FromUnsignedLong(*(uint32_t*)data); break;
                case YAPI_TYPE_UBIGINT: value = PyLong_FromUnsignedLongLong(*(uint64_t*)data); break;
                case YAPI_TYPE_FLOAT: value = PyFloat_FromDouble(((float*)var->data)[i]); break;
                default: value = PyFloat_FromDouble(*(double*)data); break;
            }
        }
        if (value == NULL) {
            return NULL;
        }
        int result = anpVarSetValue(cursor->connection->hConn, numberVar, i, value);
        Py_DECREF(value);
        if (result < 0) {
            return NULL;
        }
    }
    return numberVar;
}

// anpBindResolveParamName - resolve (and validate) the optional bind parameter
// name.
//
// name may be NULL: positional binds (yapiBindParameter) carry no name, so the
// caller passes NULL and this returns 0 without touching *nameStr. *nameStr is
// written only when name is non-NULL, matching the caller's contract of reading
// it only under the same condition.
// When name is non-NULL it must be a unicode object; it is converted to UTF-8
// and returned via *nameStr. On failure an InterfaceError is raised and -1 is
// returned.
static int anpBindResolveParamName(PyObject* name, const char** nameStr)
{
    if (name == NULL) {
        return 0;
    }
    if (!PyUnicode_Check(name)) {
        anpRaiseExceptionFromString(anpInterfaceErrorException, "the name of bind paramter is not string");
        return -1;
    }
    *nameStr = PyUnicode_AsUTF8(name);
    if (*nameStr == NULL) {
        anpRaiseExceptionFromString(anpInterfaceErrorException, "the name of bind paramter should not null");
        return -1;
    }
    return 0;
}

// anpBindComputeBindSize - compute the bindSize passed to yapiBindParameter
// (and its ByName variant).
//
// Returns var->size for a single fixed-size element; returns -2 (variable-length
// sentinel) for array binds (elements > 1) or when the packed write cursor has
// advanced (dataOffset > 0), meaning the buffer is a variable-length packed byte
// stream rather than one fixed-size element.
// The -2 sentinel is a driver-side convention that is not documented at the C
// level (yacapi/include/yacapi.h only defines YAPI_NULL_TERM_STR=-2 as the
// null-terminated-string sentinel; bindSize is forwarded through yapiBindParameter
// -> yapiCliBindParameter -> yacBindParameter into the native library without an
// explicit doc). Keep it as the established in-repo convention.
static int32_t anpBindComputeBindSize(AnpVar* var)
{
    uint32_t bindSize = var->size;
    if ((var->elements > 1) && (anpVarIsLobType(var) || var->dataOffset > 0)) {
        bindSize = -2;
    }
    return (int32_t)bindSize;
}

int anpBindVar(AnpVar* var, AnpCursor* cursor, PyObject* name, uint32_t pos)
{
    const char *nameStr;
    AnpVar *boundVar = anpBindPrepareBatchNumberVar(cursor, var);
    if (boundVar == NULL) {
        return -1;
    }
    var = boundVar;
    if (anpBindResolveParamName(name, &nameStr) < 0) {
        return YAPI_ERROR;
    }
    int32_t bindSize = anpBindComputeBindSize(var);
    if (name) {
        if (yapiBindParameterByName(cursor->hStmt, (char*)nameStr, var->bindDir, var->dbType, var->data, bindSize,
                                    var->bufferSize, var->indicator) != YAPI_SUCCESS) {
            return anpRaiseAndReturnIntException();
        }
    } else {
        if (yapiBindParameter(cursor->hStmt, pos, var->bindDir, var->dbType, var->data, bindSize, var->bufferSize,
                              var->indicator) != YAPI_SUCCESS) {
            return anpRaiseAndReturnIntException();
        }
    }
    return 0;
}

int adjustAnpVarBuffSize(AnpVar* var, uint32_t elementSize)
{
    if (var->size < elementSize) {
        size_t relocSize = (size_t)elementSize*var->elements;
        if (relocSize < (size_t)var->bufferSize * 2) {
            relocSize = (size_t)var->bufferSize * 2;  /* F-6: cast before multiply to avoid uint32 wrap */
        }

        /* OOM-004: use a temp so a failed realloc keeps var->data intact. */
        void* newData = PyMem_Realloc(var->data, relocSize);
        if (newData == NULL) {
            return -1;
        }
        var->data = newData;

        var->bufferSize = relocSize;
        var->size = elementSize;
    }

    // R2 structural tripwire: the packed write cursor plus this element must
    // fit the allocated capacity; a dataOffset that was never reset (CAP-001
    // regression) overflows here instead of silently writing out of bounds.
    if ((size_t)var->dataOffset + (size_t)elementSize > var->bufferSize) {
        anpRaiseExceptionFromString(anpProgrammingErrorException,
            "var write overflow: dataOffset + cost exceeds bufferSize");
        return -1;
    }
    return 0;
}

static int anpVarSetDecimal(AnpVar* var, uint32_t arrayPos, PyObject* value)
{
    if (var->dbType == YAPI_TYPE_NUMBER) {
        /* VAR-014 range guard: reject non-finite (Inf/NaN/sNaN) and values
         * >= 1e126 (Oracle NUMBER max ~9.999...e125) at bind time instead of
         * silently storing 'Inf'/'Nan'. */
        PyObject* isFinite = PyObject_CallMethod(value, "is_finite", NULL);
        if (isFinite == NULL) {
            return -1;
        }
        int fin = PyObject_IsTrue(isFinite);
        if (fin < 0) {
            Py_DECREF(isFinite);
            return -1;
        }
        if (!fin) {
            Py_DECREF(isFinite);
            anpRaiseExceptionFromString(anpProgrammingErrorException,
                "invalid number");
            return -1;
        }
        Py_DECREF(isFinite);

        PyObject* adjusted = PyObject_CallMethod(value, "adjusted", NULL);
        if (adjusted == NULL) {
            return -1;
        }
        long adj = PyLong_AsLong(adjusted);
        if (PyErr_Occurred()) {
            Py_DECREF(adjusted);
            return -1;
        }
        Py_DECREF(adjusted);
        if (adj >= 126 || adj < -255) {
            anpRaiseExceptionFromString(anpProgrammingErrorException,
                "value cannot be represented as an Oracle number");
            return -1;
        }

        /* VAR-014 A-scheme: dynamic picture per value shape. yacNumberFromText
         * dead-loops when the picture is >= 256 chars, so build "9"*I + ("." +
         * "9"*D) to the fixed-point string's integer/fractional digit counts
         * (a valid Oracle NUMBER has <= 38 significant digits, so this stays
         * far below 255). Use format(value, 'f') so large Decimal never
         * becomes "1E+20" (scientific notation is rejected by the parser). */
        PyObject *spec = PyUnicode_FromString("f");
        PyObject *fixStr = PyObject_Format(value, spec);
        Py_DECREF(spec);
        if (!fixStr) {
            return -1;
        }

        Py_ssize_t enCodeStrSize = 0;
        const char* bindStr = PyUnicode_AsUTF8AndSize(fixStr, &enCodeStrSize);
        if (bindStr == NULL) {
            Py_DECREF(fixStr);
            return -1;
        }

        if (enCodeStrSize > 38) {
            /* Big-exponent Decimal (e.g. 9.999...e125 -> 126-char fixed string)
             * cannot be expressed by yapiNumberFromText (it rejects > ~38
             * significant digits). Manually encode the YapiNumber bytes:
             * 0..15 = 128-bit little-endian mantissa, 16 = sign, 17 = 0,
             * 18..19 = int16 little-endian scale; value = mantissa * 10^scale. */
            Py_DECREF(fixStr);
            PyObject* tup = PyObject_CallMethod(value, "as_tuple", NULL);
            if (tup == NULL) {
                return -1;
            }
            if (!PyTuple_Check(tup) || PyTuple_GET_SIZE(tup) != 3) {
                Py_DECREF(tup);
                anpRaiseExceptionFromString(anpProgrammingErrorException,
                    "value cannot be represented as an Oracle number");
                return -1;
            }
            long sgn = PyLong_AsLong(PyTuple_GET_ITEM(tup, 0));
            PyObject* digs = PyTuple_GET_ITEM(tup, 1);
            long scale = PyLong_AsLong(PyTuple_GET_ITEM(tup, 2));
            if (PyErr_Occurred()) {
                Py_DECREF(tup);
                return -1;
            }
            if (!PyTuple_Check(digs) && !PyList_Check(digs)) {
                Py_DECREF(tup);
                anpRaiseExceptionFromString(anpProgrammingErrorException,
                    "value cannot be represented as an Oracle number");
                return -1;
            }
            Py_ssize_t ndigits = PyTuple_Check(digs) ? PyTuple_GET_SIZE(digs)
                                                     : PyList_GET_SIZE(digs);
            /* F7: strip trailing zeros so Decimal("1."+"0"*38) (value 1) is
             * not miscounted as > 38 digits; scale grows by the stripped count. */
            Py_ssize_t trailing = 0;
            while (trailing < ndigits) {
                PyObject* dv = PyTuple_Check(digs)
                    ? PyTuple_GET_ITEM(digs, ndigits - 1 - trailing)
                    : PyList_GET_ITEM(digs, ndigits - 1 - trailing);
                long d = PyLong_AsLong(dv);
                if (PyErr_Occurred() || d != 0) {
                    if (PyErr_Occurred()) { Py_DECREF(tup); return -1; }
                    break;
                }
                trailing++;
            }
            Py_ssize_t effective = ndigits - trailing;
            if (effective == 0) {
                effective = 1;  /* value is zero */
            }
            if (effective > 38) {
                Py_DECREF(tup);
                anpRaiseExceptionFromString(anpProgrammingErrorException,
                    "value cannot be represented as an Oracle number");
                return -1;
            }
            scale += (long)trailing;
            if (scale < -32768 || scale > 32767) {
                Py_DECREF(tup);
                anpRaiseExceptionFromString(anpProgrammingErrorException,
                    "value cannot be represented as an Oracle number");
                return -1;
            }
            uint8_t mantissa[16];
            memset(mantissa, 0, sizeof(mantissa));
            for (Py_ssize_t i = 0; i < effective; i++) {
                PyObject* dv = PyTuple_Check(digs) ? PyTuple_GET_ITEM(digs, i)
                                                   : PyList_GET_ITEM(digs, i);
                long d = PyLong_AsLong(dv);
                if (d < 0 || d > 9 || PyErr_Occurred()) {
                    Py_DECREF(tup);
                    anpRaiseExceptionFromString(anpProgrammingErrorException,
                        "value cannot be represented as an Oracle number");
                    return -1;
                }
                uint8_t carry = (uint8_t)d;
                for (int j = 0; j < 16; j++) {
                    uint32_t v = (uint32_t)mantissa[j] * 10u + carry;
                    mantissa[j] = (uint8_t)(v & 0xFFu);
                    carry = (uint8_t)(v >> 8);
                }
            }
            Py_DECREF(tup);

            uint8_t* out = (uint8_t*)(var->data + arrayPos * var->size);
            memcpy(out, mantissa, 16);
            out[16] = (uint8_t)(sgn ? 1 : 0);
            out[17] = 0;
            int16_t sc = (int16_t)scale;
            out[18] = (uint8_t)(sc & 0xFF);
            out[19] = (uint8_t)((sc >> 8) & 0xFF);
            var->indicator[arrayPos] = (int32_t)var->size;
            return 0;
        }

        const char* digits = bindStr;
        if (*digits == '-') {
            digits++;
        }
        const char* dot = strchr(digits, '.');
        uint32_t I, D;
        if (dot != NULL) {
            I = (uint32_t)(dot - digits);
            D = (uint32_t)strlen(dot + 1);
        } else {
            I = (uint32_t)strlen(digits);
            D = 0;
        }
        if (I == 0) {
            I = 1;  /* "0.x": the single '0' is the integer part */
        }

        uint32_t picLen = I + 1 + D;
        if (picLen > 255) {
            Py_DECREF(fixStr);
            anpRaiseExceptionFromString(anpProgrammingErrorException,
                "value cannot be represented as an Oracle number");
            return -1;
        }

        char picture[256];
        memset(picture, '9', I);
        picture[I] = '.';
        memset(picture + I + 1, '9', D);
        picture[I + 1 + D] = '\0';

        YapiResult r = yapiNumberFromText(bindStr, (uint32_t)strlen(bindStr),
                                          picture, picLen,
                                          "", 0,
                                          (YapiNumber*)(var->data + arrayPos * var->size));
        Py_DECREF(fixStr);
        if (r != YAPI_SUCCESS) {
            anpRaiseExceptionFromString(anpProgrammingErrorException,
                "failed to convert Decimal to NUMBER (value out of range or malformed)");
            return -1;
        }

        var->indicator[arrayPos] = (int32_t)var->size;
        return 0;
    }

    /* Text target (cursor.var(NUMBER) is re-typed to VARCHAR by
     * yaspyCursorVar): keep the legacy string write. */
    PyObject *strValue = PyObject_Str(value);
    if (!strValue) {
        anpRaiseExceptionFromString(anpProgrammingErrorException, "get decimal string failed");
        return -1;
    }

    Py_ssize_t enCodeStrSize = 0;
    const char* bindStr = PyUnicode_AsUTF8AndSize(strValue, &enCodeStrSize);
    if (bindStr == NULL) {
        Py_DECREF(strValue);
        return -1;
    }

    uint32_t costSize = (uint32_t)(enCodeStrSize + 1);
    if (adjustAnpVarBuffSize(var, costSize) < 0) {
        Py_DECREF(strValue);
        return -1;
    }

    strcpy(var->data + var->dataOffset, bindStr);
    var->indicator[arrayPos] = (int32_t)enCodeStrSize;
    var->dataOffset += costSize;
    var->data[var->dataOffset - 1] = '\0';

    Py_DECREF(strValue);
    return 0;
}

static int anpVarSetPyDelta(AnpVar* var, uint32_t arrayPos, PyObject* value)
{
    YapiDSInterval *dsInterval = (YapiDSInterval*)var->data;
    *(dsInterval + arrayPos) = 0;
    int deltaSeconds = PyDateTime_DELTA_GET_SECONDS(value);
    int hour = deltaSeconds / 3600;
    int seconds = deltaSeconds % 3600;
    int minutes = seconds / 60;
    seconds = seconds % 60;
    int microSeconds = PyDateTime_DELTA_GET_MICROSECONDS(value);
    int days = PyDateTime_DELTA_GET_DAYS(value);
    if (yapiDSIntervalSetDaySecond(dsInterval + arrayPos, days, hour, minutes, seconds, microSeconds) != YAPI_SUCCESS) {
        return anpRaiseAndReturnIntException();
    }
    var->indicator[arrayPos] = (int32_t)sizeof(YapiDSInterval);
    return 0;
}

static PyObject* anpVarGetJsonStringAndSize(PyObject* value, Py_ssize_t* size)
{
    PyObject* args = Py_BuildValue("(O)", value);
    if (!args) {
        anpRaiseExceptionFromString(anpProgrammingErrorException, "prepare json dumps args failed");
        return NULL;
    }
    // jsonStr is a new reference; ownership is transferred to the caller, who
    // must Py_DECREF it after consuming the borrowed UTF-8 pointer (which stays
    // valid as long as jsonStr is alive).
    PyObject* jsonStr = PyObject_CallObject((PyObject*)anpPyTypeJsonDumps, args);
    if (!jsonStr) {
        Py_DECREF(args);
        anpRaiseExceptionFromString(anpProgrammingErrorException, "json dumps failed");
        return NULL;
    }
    Py_ssize_t  enCodeStrSize = 0;
    const char* bindStr = PyUnicode_AsUTF8AndSize(jsonStr, &enCodeStrSize);
    if (bindStr == NULL) {
        Py_DECREF(args);
        Py_DECREF(jsonStr);
        return NULL;
    }
    *size = enCodeStrSize;
    Py_DECREF(args);
    return jsonStr;
}

// F2 (VAR-009): reset a temporary LOB before writing so that repeated setvalue
// overwrites instead of appends (yapiLobWrite appends). Only for temp LOBs.
static int anpLobResetTemporary(YapiConnect* hConn, AnpVar* var, uint32_t arrayPos)
{
    YapiLobLocator* loc;
    if (!var->isLobTemporary || hConn == NULL) {
        return 0;
    }
    YapiLobLocator** slot = (YapiLobLocator**)(var->data + arrayPos * sizeof(YapiLobLocator*));
    loc = *slot;
    if (loc == NULL) {
        return 0;
    }
    // P2 (VAR-010): invalidate the getvalue cache so a subsequent getvalue
    // re-reads the freshly written value instead of returning stale cache.
    Py_CLEAR(var->typeData.lobCacheObj);
    // VAR-022: yapiLobRead keeps its read position on the locator handle; a
    // reused handle sits at EOF after a getvalue, so the next read returns 0
    // bytes. Free the old handle and allocate a fresh one (position starts 0).
    if (yapiLobFreeTemporary(hConn, loc) != YAPI_SUCCESS) {
        return anpRaiseAndReturnIntException();
    }
    (void)yapiLobDescFree(loc, var->transType);

    YapiLobLocator* newLoc = NULL;
    if (yapiLobDescAlloc(hConn, var->transType, (void**)&newLoc) != YAPI_SUCCESS) {
        return anpRaiseAndReturnIntException();
    }
    if (yapiLobCreateTemporary(hConn, newLoc) != YAPI_SUCCESS) {
        (void)yapiLobDescFree(newLoc, var->transType);
        return anpRaiseAndReturnIntException();
    }
    *slot = newLoc;
    return 0;
}

int anpVarSetValue(YapiConnect* hConn, AnpVar* var, uint32_t arrayPos, PyObject* value)
{
    // CAP-001: dataOffset is a packed write cursor over var->data. It must
    // restart at element 0 for scalar vars and for the first row (arrayPos==0)
    // of a new bind batch; within an array bind it keeps accumulating across
    // arrayPos > 0. Resetting here is the single choke point for all 8
    // dataOffset write sites (decimal/unicode/bytes/number-as-string/json).
    if (arrayPos == 0) {
        var->dataOffset = 0;
    }
    if (value == Py_None){
        var->indicator[arrayPos] = YAPI_NULL_DATA;
        if (var->dbType == YAPI_TYPE_UNKNOWN) {
            var->dbType = YAPI_TYPE_VARCHAR;
        }
        return 0;
    }

    /* VAR-028: a VECTOR var's data slot holds YapiVector* pointers; any
     * non-array value (list/str/tuple/int/...) would fall through to a general
     * branch that writes raw bytes there, and anpVarFree would re-read them as
     * YapiVector* -> crash on del. Reject non-array values for VECTOR. */
    if (var->dbType == YAPI_TYPE_VECTOR && !PyObject_TypeCheck(value, anpPyTypeArray)) {
        anpRaiseExceptionFromString(anpProgrammingErrorException,
                                    "VECTOR value must be array.array('f' or 'd')");
        return -1;
    }

    if (var->connection->useNativeType && var->dbType == YAPI_TYPE_NUMBER &&
        (PyBool_Check(value) ||
         (!PyLong_Check(value) && !PyFloat_Check(value) &&
          (anpPyTypeDecimal == NULL || !PyObject_TypeCheck(value, anpPyTypeDecimal))))) {
        anpRaiseExceptionFromString(anpNotSupportedException,
            "NUMBER batch values must be int or float (or None)");
        return -1;
    }

    if (PyBool_Check(value)) {
        /* F-1/VAR-029: explicit BOOL vars use var->size == 1 (getDefaultTypeSize);
         * writing int32 here overflowed arraysize slots. Write per var->size:
         * int8 when narrower than int32, else int32. */
        char* slot = (char*)var->data + arrayPos * var->size;
        if (var->size < sizeof(int32_t)) {
            *(int8_t*)slot = (int8_t)(PyObject_IsTrue(value) ? 1 : 0);
            var->indicator[arrayPos] = (int32_t)sizeof(int8_t);
        } else {
            *(int32_t*)slot = (PyObject_IsTrue(value) ? 1 : 0);
            var->indicator[arrayPos] = (int32_t)sizeof(int32_t);
        }
        return 0;
    }

    if (PyUnicode_Check(value)) {
        /* National types: store UTF-16LE to match client fetch encoding. */
        if (!anpVarIsLobType(var) &&
            (var->dbType == YAPI_TYPE_NCHAR || var->dbType == YAPI_TYPE_NVARCHAR)) {
            PyObject *encoded = PyUnicode_AsEncodedString(value, "utf-16-le", "strict");
            Py_ssize_t enCodeStrSize;
            const char *bindStr;
            uint32_t costSize;

            if (encoded == NULL) {
                return -1;
            }
            enCodeStrSize = PyBytes_GET_SIZE(encoded);
            bindStr = PyBytes_AS_STRING(encoded);
            costSize = (uint32_t)enCodeStrSize;
            if (adjustAnpVarBuffSize(var, costSize) < 0) {
                Py_DECREF(encoded);
                return -1;
            }
            memcpy(var->data + var->dataOffset, bindStr, (size_t)enCodeStrSize);
            var->indicator[arrayPos] = (int32_t)enCodeStrSize;
            var->dataOffset += costSize;
            Py_DECREF(encoded);
            return 0;
        }

        Py_ssize_t enCodeStrSize = 0;
        const char* bindStr = PyUnicode_AsUTF8AndSize(value, &enCodeStrSize);
        if (bindStr == NULL) {
            return -1;
        }

        if (anpVarIsLobType(var)) {
            if (anpLobResetTemporary(hConn, var, arrayPos) < 0) {
                return -1;
            }
            if (yapiLobWrite(hConn, *(YapiLobLocator**)(var->data + arrayPos * sizeof(YapiLobLocator*)), NULL,
                             (uint8_t*)bindStr,
                             (uint64_t)enCodeStrSize) != YAPI_SUCCESS) {
                return anpRaiseAndReturnIntException();
            }
            var->indicator[arrayPos] = (int32_t)enCodeStrSize;
        } else {
            if (var->dbType == YAPI_TYPE_BOOL) {
                int32_t* iv = (int32_t*)var->data;
                iv[arrayPos] = PyObject_IsTrue(value) ? 1 : 0;
                var->indicator[arrayPos] = (int32_t)sizeof(int32_t);
                return 0;
            }
            uint32_t costSize = (uint32_t)(enCodeStrSize + 1);
            if (adjustAnpVarBuffSize(var, costSize) < 0) {
                return -1;
            }

            memcpy(var->data + var->dataOffset, bindStr, enCodeStrSize);
            var->indicator[arrayPos] = (int32_t)enCodeStrSize;
            var->dataOffset += costSize;
            var->data[var->dataOffset - 1] = '\0';
        }
        return 0;
    }

    if (PyBytes_Check(value)) {
        if (anpVarIsLobType(var)) {
             if (anpLobResetTemporary(hConn, var, arrayPos) < 0) {
                 return -1;
             }
             if (yapiLobWrite(hConn, *(YapiLobLocator**)(var->data + arrayPos * sizeof(YapiLobLocator*)), NULL,
                (uint8_t*)PyBytes_AS_STRING(value), (int)PyBytes_GET_SIZE(value)) != YAPI_SUCCESS) {
                return anpRaiseAndReturnIntException();
             }
             var->indicator[arrayPos] = (int32_t)PyBytes_GET_SIZE(value);
             return 0;
        }
        if (var->dbType == YAPI_TYPE_BOOL) {
            int32_t* iv = (int32_t*)var->data;
                iv[arrayPos] = PyObject_IsTrue(value) ? 1 : 0;
                var->indicator[arrayPos] = (int32_t)sizeof(int32_t);
            return 0;
        }

        Py_ssize_t byteSize = PyBytes_GET_SIZE(value);
        if (byteSize == 0) {
            var->indicator[arrayPos] = YAPI_NULL_DATA;
            return 0;
        }

        /* National types: treat input bytes as UTF-8 text, store as UTF-16LE. */
        if (var->dbType == YAPI_TYPE_NCHAR || var->dbType == YAPI_TYPE_NVARCHAR) {
            PyObject *uni;
            PyObject *encoded;
            Py_ssize_t enCodeStrSize;
            const char *bindStr;
            uint32_t costSize;

            uni = PyUnicode_DecodeUTF8(PyBytes_AS_STRING(value), byteSize, "strict");
            if (uni == NULL) {
                return -1;
            }
            encoded = PyUnicode_AsEncodedString(uni, "utf-16-le", "strict");
            Py_DECREF(uni);
            if (encoded == NULL) {
                return -1;
            }
            enCodeStrSize = PyBytes_GET_SIZE(encoded);
            bindStr = PyBytes_AS_STRING(encoded);
            costSize = (uint32_t)enCodeStrSize;
            if (adjustAnpVarBuffSize(var, costSize) < 0) {
                Py_DECREF(encoded);
                return -1;
            }
            memcpy(var->data + var->dataOffset, bindStr, (size_t)enCodeStrSize);
            var->indicator[arrayPos] = (int32_t)enCodeStrSize;
            var->dataOffset += costSize;
            Py_DECREF(encoded);
            return 0;
        }

        /* CHAR/VARCHAR text: reserve trailing '\0'; BINARY keeps raw bytes only. */
        int isTextType = (var->dbType == YAPI_TYPE_CHAR || var->dbType == YAPI_TYPE_VARCHAR ||
                          var->dbType == YAPI_TYPE_ROWID || var->dbType == YAPI_TYPE_BIT ||
                          var->dbType == YAPI_TYPE_YM_INTERVAL);
        uint32_t costSize = isTextType ? (uint32_t)(byteSize + 1) : (uint32_t)byteSize;
        if (adjustAnpVarBuffSize(var, costSize) < 0) {
            return -1;
        }

        memcpy(var->data + var->dataOffset, PyBytes_AS_STRING(value), byteSize);
        var->indicator[arrayPos] = (int32_t)byteSize;
        var->dataOffset += costSize;
        if (isTextType) {
            var->data[var->dataOffset - 1] = '\0';
        }
        return 0;
    }
    
    if (PyLong_Check(value)) {
        if (var->dbType == YAPI_TYPE_VARCHAR) {
            Py_ssize_t  enCodeStrSize = 0;
            PyObject*   numberStr = PyObject_Str(value);
            const char* bindStr = PyUnicode_AsUTF8AndSize(numberStr, &enCodeStrSize);
            if (bindStr == NULL) {
                return -1;
            }
            uint32_t costSize = (uint32_t)(enCodeStrSize + 1);
            if (adjustAnpVarBuffSize(var, NUMBER_STRING_BUFFER_SIZE) < 0) {
                return -1;
            }

            strcpy(var->data + var->dataOffset, bindStr);
            var->indicator[arrayPos] = (int32_t)enCodeStrSize;
            var->dataOffset += costSize;
            var->data[var->dataOffset - 1] = '\0';
            return 0;
        } else if (var->dbType == YAPI_TYPE_NUMBER) {
            Py_ssize_t  enCodeStrSize = 0;
            PyObject*   numberStr = PyObject_Str(value);
            const char* bindStr = PyUnicode_AsUTF8AndSize(numberStr, &enCodeStrSize);
            if (bindStr == NULL) {
                return -1;
            }
            if (yapiNumberFromText(bindStr, strlen(bindStr), NUMBER_FROM_INTEGER_STRING_FMT,
                                   NUMBER_FROM_INTEGER_STRING_FMT_STR_LEN, NULL, 0,
                                   (YapiNumber*)(var->data + arrayPos * var->size)) != YAPI_SUCCESS) {
                Py_DECREF(numberStr);
                return anpRaiseAndReturnIntException();
            }

            Py_DECREF(numberStr);

            var->indicator[arrayPos] = var->size;
            return 0;
        } else if (var->dbType == YAPI_TYPE_BOOL) {
            int32_t* iv = (int32_t*)var->data;
                iv[arrayPos] = PyObject_IsTrue(value) ? 1 : 0;
                var->indicator[arrayPos] = (int32_t)sizeof(int32_t);
            return 0;
        } else if (var->dbType == YAPI_TYPE_DOUBLE) {
            // value is int but the column is bound as DOUBLE (first row float):
            // coerce to double instead of writing an int64 bit pattern into the
            // double slot.
            double* dv = (double*)var->data;
            dv[arrayPos] = PyLong_AsDouble(value);
            var->indicator[arrayPos] = (int32_t)sizeof(double);
            return 0;
        } else if (var->dbType == YAPI_TYPE_FLOAT) {
            float* fv = (float*)var->data;
            fv[arrayPos] = (float)PyLong_AsDouble(value);
            var->indicator[arrayPos] = (int32_t)sizeof(float);
            return 0;
        }

        int64_t* iv = (int64_t*)var->data;
        int64_t  bindValue = PyLong_AsLongLong(value);
        PyObject* pyError = PyErr_Occurred();
        if ((bindValue == -1L) && (pyError != NULL)) {
            PyErr_SetString(pyError, "fail to get long long value from PyObject");
            return -1;
        }

        iv[arrayPos] = bindValue;
        var->indicator[arrayPos] = (int32_t)sizeof(int64_t);
        return 0;
    }

    if (PyFloat_Check(value)) {
        double raw = PyFloat_AsDouble(value);
        bool numericTarget = anpVarIsNativeNumericType(var->dbType) ||
                             var->dbType == YAPI_TYPE_NUMBER;
        if (numericTarget && (Py_IS_NAN(raw) || Py_IS_INFINITY(raw))) {
            anpRaiseExceptionFromString(anpProgrammingErrorException, "invalid number");
            return -1;
        }
        if (numericTarget && (raw <= -1e126 || raw >= 1e126)) {
            anpRaiseExceptionFromString(anpProgrammingErrorException,
                "value cannot be represented as an Oracle number");
            return -1;
        }
        if (var->dbType == YAPI_TYPE_BOOL) {
            int32_t* iv = (int32_t*)var->data;
                iv[arrayPos] = PyObject_IsTrue(value) ? 1 : 0;
                var->indicator[arrayPos] = (int32_t)sizeof(int32_t);
            return 0;
        }
        if (var->dbType == YAPI_TYPE_VARCHAR) {
            Py_ssize_t  enCodeStrSize = 0;
            PyObject*   numberStr = PyObject_Str(value);
            const char* bindStr = PyUnicode_AsUTF8AndSize(numberStr, &enCodeStrSize);
            if (bindStr == NULL) {
                return -1;
            }
            uint32_t costSize = (uint32_t)(enCodeStrSize + 1);
            if (adjustAnpVarBuffSize(var, NUMBER_STRING_BUFFER_SIZE) < 0) {
                return -1;
            }

            strcpy(var->data + var->dataOffset, bindStr);
            var->indicator[arrayPos] = (int32_t)enCodeStrSize;
            var->dataOffset += costSize;
            var->data[var->dataOffset - 1] = '\0';
            return 0;
        }
        if (var->dbType == YAPI_TYPE_DOUBLE) {
          double* dv = (double*)var->data;
          dv[arrayPos] = PyFloat_AsDouble(value);
          var->indicator[arrayPos] = (int32_t)sizeof(double);
          return 0;
        }
        if (var->dbType >= YAPI_TYPE_TINYINT && var->dbType <= YAPI_TYPE_UBIGINT) {
            // value is float but the column is bound as an integer type: coerce
            // to int64 instead of writing a 4-byte float into an 8-byte slot.
            int64_t* iv = (int64_t*)var->data;
            iv[arrayPos] = (int64_t)PyFloat_AsDouble(value);
            var->indicator[arrayPos] = (int32_t)sizeof(int64_t);
            return 0;
        }
        if (var->dbType == YAPI_TYPE_NUMBER) {
            // Convert the float to a NUMBER via its binary representation; the
            // integer-only text format used for int rows rejects a decimal point.
            double raw = PyFloat_AsDouble(value);
            if (yapiNumberFromReal(&raw, (uint32_t)sizeof(double),
                                   (YapiNumber*)(var->data + arrayPos * var->size)) != YAPI_SUCCESS) {
                return anpRaiseAndReturnIntException();
            }
            var->indicator[arrayPos] = var->size;
            return 0;
        }
        float* fv = (float*)var->data;
        fv[arrayPos] = (float)PyFloat_AsDouble(value);
        var->indicator[arrayPos] = (int32_t)sizeof(float);
        return 0;
    }

    if (PyDateTime_Check(value)) {
        YapiTimestamp *timeStamp = (YapiTimestamp*)var->data;
        int year = PyDateTime_GET_YEAR(value);
        int month = PyDateTime_GET_MONTH(value);
        int day = PyDateTime_GET_DAY(value);
        int hour = PyDateTime_DATE_GET_HOUR(value);
        int minute = PyDateTime_DATE_GET_MINUTE(value);
        int second = PyDateTime_DATE_GET_SECOND(value);
        int microSec = PyDateTime_DATE_GET_MICROSECOND(value);
        if (yapiTimestampSetTimestamp(timeStamp + arrayPos, (int16_t)year, (uint8_t)month, (uint8_t)day, (uint8_t)hour,
            (uint8_t)minute, (uint8_t)second, (uint32_t)microSec) != YAPI_SUCCESS) {
            return anpRaiseAndReturnIntException();
        }
        var->indicator[arrayPos] = (int32_t)sizeof(YapiTimestamp);
        
        return 0;
    }

    if (PyDate_Check(value)) {
        YapiDate *date = (YapiDate*)var->data;
        int year = PyDateTime_GET_YEAR(value);
        int month = PyDateTime_GET_MONTH(value);
        int day = PyDateTime_GET_DAY(value);
        if (yapiDateSetDate(date + arrayPos, (int16_t)year, (uint8_t)month, (uint8_t)day) != YAPI_SUCCESS) {
            return anpRaiseAndReturnIntException();
        }
        var->indicator[arrayPos] = (int32_t)sizeof(YapiDate);

        return 0;
    }

    if (PyTime_Check(value)) {
        YapiShortTime *shortTime = (YapiShortTime*)var->data;
        int hour = PyDateTime_TIME_GET_HOUR(value);
        int minute = PyDateTime_TIME_GET_MINUTE(value);
        int second = PyDateTime_TIME_GET_SECOND(value);
        int microSec = PyDateTime_TIME_GET_MICROSECOND(value);
        if (yapiShortTimeSetShortTime(shortTime + arrayPos, (uint8_t)hour, (uint8_t)minute,
            (uint8_t)second, (uint32_t)microSec) != YAPI_SUCCESS) {
            return anpRaiseAndReturnIntException();
        }
        var->indicator[arrayPos] = (int32_t)sizeof(YapiShortTime);

        return 0;
    }

    if (PyObject_TypeCheck(value, anpPyTypeDecimal)) {
        return anpVarSetDecimal(var, arrayPos, value);
    }

    if (PyDelta_Check(value)) {
        return anpVarSetPyDelta(var, arrayPos, value);
    }

    if (PyList_Check(value) || PyDict_Check(value)) {
        Py_ssize_t enCodeStrSize = 0;
        PyObject* jsonStr = anpVarGetJsonStringAndSize(value, &enCodeStrSize);
        if (jsonStr == NULL) {
            return -1;
        }
        const char* bindStr = PyUnicode_AsUTF8(jsonStr);

        if (anpVarIsLobType(var)) {
            if (anpLobResetTemporary(hConn, var, arrayPos) < 0) {
                return -1;
            }
            if (yapiLobWrite(hConn, *(YapiLobLocator**)(var->data + arrayPos * sizeof(YapiLobLocator*)), NULL,
                             (uint8_t*)bindStr,
                             (uint64_t)enCodeStrSize) != YAPI_SUCCESS) {
                Py_DECREF(jsonStr);
                return anpRaiseAndReturnIntException();
            }
            var->indicator[arrayPos] = (int32_t)enCodeStrSize;
        } else {
            uint32_t costSize = (uint32_t)(enCodeStrSize + 1);
            if (adjustAnpVarBuffSize(var, costSize) < 0) {
                Py_DECREF(jsonStr);
                return -1;
            }

            strcpy(var->data + var->dataOffset, bindStr);
            var->indicator[arrayPos] = (int32_t)enCodeStrSize;
            var->dataOffset += costSize;
            var->data[var->dataOffset - 1] = '\0';
        }
        Py_DECREF(jsonStr);
        return 0;
    }

    if (PyObject_TypeCheck(value, anpPyTypeArray)) {
        // For VECTOR type, we need to convert array to YapiVector
        // Reuse existing vector if it exists
        YapiVector* vector = *((YapiVector**)(var->data + arrayPos * sizeof(YapiVector*)));
        if (vector == NULL) {
            // Allocate new vector if it doesn't exist
            if (yapiDescAlloc2(anpEnv, (void**)&vector, YAPI_DESC_VECTOR) != YAPI_SUCCESS) {
                return anpRaiseAndReturnIntException();
            }
            // Store the vector pointer in data
            *((YapiVector**)(var->data + arrayPos * sizeof(YapiVector*))) = vector;
        }
        
        // Get array type code and buffer info
        PyObject* typecodeObj = PyObject_GetAttrString(value, "typecode");
        if (!typecodeObj) {
            return -1;
        }
        
        const char* typecode = PyUnicode_AsUTF8(typecodeObj);
        Py_DECREF(typecodeObj);
        
        if (!typecode) {
            return -1;
        }
        
        // Determine YapiVectorFormat based on array typecode
        YapiVectorFormat format;
        uint16_t dim = 0;
        Py_ssize_t dimLen = PyObject_Length(value);
        if (dimLen <= 0 || dimLen > 65535) {
            anpRaiseExceptionFromString(anpProgrammingErrorException, "VECTOR dimension must be in [1, 65535]");
            return -1;
        }
        dim = (uint16_t)dimLen;
        
        if (strcmp(typecode, "f") == 0) {  // float
            format = YAPI_VECTOR_FORMAT_FLOAT32;
        } else if (strcmp(typecode, "d") == 0) {  // double
            format = YAPI_VECTOR_FORMAT_FLOAT64;
        } else {
            anpRaiseExceptionFromString(anpNotSupportedException, "Unsupported array type for VECTOR");
            return -1;
        }
        
        // Store the format in var for later use in anpVarToPython
        var->typeData.vectorFormat = format;
        
        // Get array buffer
        PyObject* bufferObj = PyObject_CallMethod(value, "tobytes", NULL);
        if (!bufferObj) {
            return -1;
        }
        
        if (!PyBytes_Check(bufferObj)) {
            Py_DECREF(bufferObj);
            anpRaiseExceptionFromString(anpProgrammingErrorException, "Failed to get bytes from array");
            return -1;
        }
        
        uint8_t* arrayBuffer = (uint8_t*)PyBytes_AS_STRING(bufferObj);
        uint32_t bufferLen = (uint32_t)PyBytes_GET_SIZE(bufferObj);
        
        // Convert array to YapiVector
        if (yapiVectorFromArray(vector, format, dim, arrayBuffer, bufferLen, 0) != YAPI_SUCCESS) {
            Py_DECREF(bufferObj);
            return anpRaiseAndReturnIntException();
        }
        
        Py_DECREF(bufferObj);

        // Store the vector pointer in data
        *((YapiVector**)(var->data + arrayPos * sizeof(YapiVector*))) = vector;
        var->indicator[arrayPos] = (int32_t)sizeof(YapiVector*);
        return 0;
    }

    anpRaiseExceptionFromString(anpNotSupportedException, "not support type");
    return -1;
}

int anpGetSize(PyObject * value)
{
    if (value == Py_None) {
        return 1;
    }

    if (PyBool_Check(value)) {
        return (int)sizeof(int32_t);
    }

    if (PyUnicode_Check(value)) {
        Py_ssize_t size = 0;
        PyUnicode_AsUTF8AndSize(value, &size);
        return (int)(size + 1);
    }

    if (PyBytes_Check(value)) {
        return (int)PyBytes_GET_SIZE(value) + 1;
    }

    if (PyLong_Check(value)) {
        int overflow = 0;
        PyLong_AsLongLongAndOverflow(value, &overflow);
        if (overflow) {
            return sizeof(YapiNumber);
        }
        return 8;
    }

    if (PyFloat_Check(value)) {
        return 8;
    }

    if (PyDateTime_Check(value)) {
        return sizeof(YapiTimestamp);
    }

    if (PyDate_Check(value)) {
        return sizeof(YapiDate);
    }

    if (PyTime_Check(value)) {
        return sizeof(YapiShortTime);
    }

    if (PyObject_TypeCheck(value, anpPyTypeDecimal)) {
        return sizeof(YapiNumber);
    }

    if (PyDelta_Check(value)) {
        return sizeof(YapiDSInterval);
    }

    if (PyList_Check(value) || PyDict_Check(value)) {
        Py_ssize_t enCodeStrSize = 0;
        PyObject* jsonStr = anpVarGetJsonStringAndSize(value, &enCodeStrSize);
        if (jsonStr == NULL) {
            return -1;
        }
        Py_DECREF(jsonStr);
        return (int)(enCodeStrSize + 1);
    }

    if (PyObject_TypeCheck(value, anpPyTypeArray)) {
        // For VECTOR type, we store pointers to YapiVector objects, not the struct itself
        return sizeof(YapiVector*);
    }

    return 0;
}

YapiType anpGetType(PyObject * value)
{
    if (value == Py_None) {
        return 0;
    }

    if (PyBool_Check(value)) {
        return YAPI_TYPE_INTEGER;
    }

    if (PyUnicode_Check(value)) {
        return YAPI_TYPE_VARCHAR;
    }

    if (PyBytes_Check(value)) {
        return YAPI_TYPE_BINARY;
    }

    if (PyLong_Check(value)) {
        int overflow = 0;
        PyLong_AsLongLongAndOverflow(value, &overflow);
        if (overflow) {
            return YAPI_TYPE_NUMBER;
        }
        return YAPI_TYPE_BIGINT;
    }

    if (PyFloat_Check(value)) {
        return YAPI_TYPE_DOUBLE;
    }

    if (PyDateTime_Check(value)) {
        return YAPI_TYPE_TIMESTAMP;
    }

    if (PyDate_Check(value)) {
        return YAPI_TYPE_DATE;
    }

    if (PyTime_Check(value)) {
        return YAPI_TYPE_SHORTTIME;
    }

    if (PyObject_TypeCheck(value, anpPyTypeDecimal)) {
        return YAPI_TYPE_NUMBER;
    }

    if (PyDelta_Check(value)) {
        return YAPI_TYPE_DS_INTERVAL;
    }

    if (PyList_Check(value) || PyDict_Check(value)) {
        return YAPI_TYPE_VARCHAR;
    }

    if (PyObject_TypeCheck(value, anpPyTypeArray)) {
        return YAPI_TYPE_VECTOR;
    }

    return 0;
}

void anpAdjustVarTypeSize(PyObject* value, uint32_t* size,YapiType* type)
{
    *type = anpGetType(value);
    *size = (Py_ssize_t)anpGetSize(value);
}

AnpVar* anpVarNewByValue(AnpCursor* cursor, PyObject* value, Py_ssize_t numElements, bool bindIn)
{
    int isArray = 0;
    Py_ssize_t size = 0;
    Py_ssize_t i = 0;
    Py_ssize_t tempSize = 0;
    YapiType type = 0;
    char message[250];

    if (PyList_Check(value)) {
        isArray = 1;
        for (i = 0; i < PyList_GET_SIZE(value); i++) {
            PyObject * obj = PyList_GET_ITEM(value, i);

            YapiType tmpType = anpGetType(obj);
            if (type == 0) {
                type = tmpType;
            } else if (type != tmpType) {
                snprintf(message, sizeof(message),
                         "element %u value is not the same type as previous "
                         "elements", (unsigned) i);
                return (AnpVar *)anpRaiseExceptionFromString(anpNotSupportedException, message);
            }
            tempSize = anpGetSize(obj);
            if (tempSize > size) {
                size = tempSize;
            }
        }
    } else {
        size = anpGetSize(value);
        if (size < 0) {
            return NULL;
        }
        type = anpGetType(value);
    }

    VarAssist assist = {.isArray = isArray, .numElements = numElements,
        .size = size, .type = type, .bindIn = bindIn};
    return anpNewVar(cursor, &assist);
}
