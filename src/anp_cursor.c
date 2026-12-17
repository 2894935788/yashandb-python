#include "anp_cursor.h"
#include "structmember.h"
#include "anp_exception.h"
#include "anp_var.h"
#include "anp_api_type.h"
#include "anp_fetchinfo.h"


static int anpCursorInit(AnpCursor* cursor, PyObject* arguments, PyObject* keywordArgs)
{
    /* LIF-002: reject repeated __init__ (would leave the previous cursor in
     * connection->openCursors dangling). */
    if (cursor->connection != NULL) {
        anpRaiseExceptionFromString(anpInterfaceErrorException, "cursor already initialized");
        return -1;
    }

    static char*   keywords[] = {"connection", "scrollable", NULL};
    PyObject*      scrollObject;
    AnpConnection* connection;

    scrollObject = NULL;
    if (!PyArg_ParseTupleAndKeywords(arguments, keywordArgs, "O!|O", keywords, &anchorPyTypeConnection, &connection,
                                     &scrollObject)) {
        return -1;
    }

    Py_INCREF(connection);
    cursor->arraySize = 100;
    cursor->connection = connection;
    cursor->isOpen = 1;
    cursor->isFail = 0;
    cursor->nextCursor = NULL;
    anpConnectionRegisterCursor(connection, cursor);

    return 0;
}

static PyObject* anpCursorNew(PyTypeObject* type, PyObject* args, PyObject* keywordArgs)
{
    return type->tp_alloc(type, 0);
}

static bool anpCursorIsOpen(AnpCursor* cursor)
{
    if (!cursor->isOpen) {
        anpRaiseExceptionFromString(anpInterfaceErrorException, "not open");
        return YAPI_FALSE;
    }
    return anpConnectionIsConnected(cursor->connection);
}

uint32_t anpGetDisplaySize(YapiColumnDesc* desc)
{
    uint32_t displaySize;
    switch (desc->type) {
        case YAPI_TYPE_CHAR:
        case YAPI_TYPE_VARCHAR:
        case YAPI_TYPE_NCHAR:
        case YAPI_TYPE_NVARCHAR:
        case YAPI_TYPE_CLOB:
        case YAPI_TYPE_NCLOB:
            displaySize = codSizeAlign4(desc->size) + 1;
            break;

        case YAPI_TYPE_BINARY:
        case YAPI_TYPE_BLOB:
        case YAPI_TYPE_JSON:
            displaySize = codSizeAlign4(desc->size * 2);
            break;

        case YAPI_TYPE_DATE:
            displaySize = 32;
            break;

        case YAPI_TYPE_TIMESTAMP:
        case YAPI_TYPE_TIMESTAMP_TZ:
        case YAPI_TYPE_TIMESTAMP_LTZ:
            displaySize = 64;
            break;

        case YAPI_TYPE_TINYINT:
            displaySize = 5;
            break;

        case YAPI_TYPE_SMALLINT:
            displaySize = 8;
            break;

        case YAPI_TYPE_INTEGER:
            displaySize = 12;
            break;

        case YAPI_TYPE_BIGINT:
        case YAPI_TYPE_FLOAT:
        case YAPI_TYPE_DOUBLE:
            displaySize = 21;
            break;

        case YAPI_TYPE_NUMBER:
        case YAPI_TYPE_NUMBER_FLOAT:
            displaySize = codSizeAlign4(desc->precision + 8);
            break;

        case YAPI_TYPE_BIT:
            displaySize = desc->size + 1;
            break;

        case YAPI_TYPE_ROWID:
            displaySize = 24;
            break;

        default:
            displaySize = 0;
            break;
    }
    return displaySize;
}

static void anpCursorItemDescriptionSetVectorAttrs(AnpCursor* cursor, PyObject* kwargs, YapiColumnDesc* desc, uint32_t pos)
{
    // For VECTOR type, set size, precision, scale all to None to align with Oracle
    PyObject* internal_size_obj = Py_None;
    Py_INCREF(Py_None);
    PyObject* precision_obj = Py_None;
    Py_INCREF(Py_None);
    PyObject* scale_obj = Py_None;
    Py_INCREF(Py_None);
    
    // For VECTOR type, also set vector_dimension and vector_format
    // Get column attributes for VECTOR type
    uint16_t dimension = 0;
    YapiVectorFormat format = YAPI_VECTOR_FORMAT_FLEX;
    
    // Try to get dimension from column attribute
    yapiColAttribute(cursor->hStmt, pos, YAPI_COL_ATTR_VECTOR_DIMENSION, &dimension, sizeof(dimension), NULL);
    
    // Try to get format from column attribute
    yapiColAttribute(cursor->hStmt, pos, YAPI_COL_ATTR_VECTOR_DATA_FORMAT, &format, sizeof(format), NULL);
    
    // Set vector_dimension
    PyObject* vector_dimension_obj = PyLong_FromLong(dimension);
    if (vector_dimension_obj != NULL) {
        PyDict_SetItemString(kwargs, "vector_dimension", vector_dimension_obj);
        Py_DECREF(vector_dimension_obj);
    }
    
    // Set vector_format
    PyObject* vector_format_obj = anpGetVectorFormatObject(format);
    if (vector_format_obj != NULL) {
        PyDict_SetItemString(kwargs, "vector_format", vector_format_obj);
        Py_DECREF(vector_format_obj);
    }
    
    // Set internal_size, precision, scale
    PyDict_SetItemString(kwargs, "internal_size", internal_size_obj);
    PyDict_SetItemString(kwargs, "precision", precision_obj);
    PyDict_SetItemString(kwargs, "scale", scale_obj);
}

static void anpCursorItemDescriptionSetRegularAttrs(PyObject* kwargs, YapiColumnDesc* desc)
{
    // For non-VECTOR types, set regular attributes
    PyObject* internal_size_obj;
    if (desc->size == 0) {
        internal_size_obj = Py_None;
        Py_INCREF(Py_None);
    } else {
        internal_size_obj = PyLong_FromLong(desc->size);
    }
    PyDict_SetItemString(kwargs, "internal_size", internal_size_obj);
    Py_DECREF(internal_size_obj);
    
    /* R2 (t160): revert t157's precision/scale restriction - oracle_test expects
     * per-type passthrough (NCLOB scale=127, INTERVAL 2/6, NUMBER 9/0, ...).
     * desc={0} zero-init is retained. */
    PyObject* precision_obj;
    if (desc->precision != 255) {
        precision_obj = PyLong_FromLong(desc->precision);
    } else {
        precision_obj = Py_None;
        Py_INCREF(Py_None);
    }
    PyDict_SetItemString(kwargs, "precision", precision_obj);
    Py_DECREF(precision_obj);
    
    PyObject* scale_obj;
    if (desc->scale != -128) {
        scale_obj = PyLong_FromLong(desc->scale);
    } else {
        scale_obj = Py_None;
        Py_INCREF(Py_None);
    }
    PyDict_SetItemString(kwargs, "scale", scale_obj);
    Py_DECREF(scale_obj);
    
    // For non-VECTOR types, set vector_dimension and vector_format to None
    PyObject* vector_dimension_obj = Py_None;
    Py_INCREF(Py_None);
    PyDict_SetItemString(kwargs, "vector_dimension", vector_dimension_obj);
    Py_DECREF(vector_dimension_obj);
    
    PyObject* vector_format_obj = Py_None;
    Py_INCREF(Py_None);
    PyDict_SetItemString(kwargs, "vector_format", vector_format_obj);
    Py_DECREF(vector_format_obj);
}

static PyObject* anpCursorItemDescription(AnpCursor* cursor, uint32_t pos)
{
    YapiColumnDesc desc = {0};  /* FETCH-001: zero-init so unused fields are not garbage */
    if (yapiDescribeCol2(cursor->hStmt, pos, &desc) != YAPI_SUCCESS) {
        return NULL;
    }

    // Create arguments for FetchInfo constructor
    PyObject* args = PyTuple_New(0);
    if (args == NULL) {
        return NULL;
    }
    
    PyObject* kwargs = PyDict_New();
    if (kwargs == NULL) {
        Py_DECREF(args);
        return NULL;
    }
    
    // name
    PyObject* name_obj = PyUnicode_Decode(desc.name, strlen(desc.name), NULL, NULL);
    if (name_obj == NULL) {
        Py_DECREF(args);
        Py_DECREF(kwargs);
        return NULL;
    }
    PyDict_SetItemString(kwargs, "name", name_obj);
    Py_DECREF(name_obj);
    
    // type
    PyObject* type_obj = PyLong_FromLong(desc.type);
    if (type_obj == NULL) {
        Py_DECREF(args);
        Py_DECREF(kwargs);
        return NULL;
    }
    PyDict_SetItemString(kwargs, "type", type_obj);
    Py_DECREF(type_obj);
    
    // display_size
    int itemDisplaySize = anpGetDisplaySize(&desc);
    PyObject* display_size_obj;
    if (itemDisplaySize == 0) {
        display_size_obj = Py_None;
        Py_INCREF(Py_None);
    } else {
        display_size_obj = PyLong_FromLong(itemDisplaySize);
        if (display_size_obj == NULL) {
            Py_DECREF(args);
            Py_DECREF(kwargs);
            return NULL;
        }
    }
    PyDict_SetItemString(kwargs, "display_size", display_size_obj);
    Py_DECREF(display_size_obj);
    
    // Set attributes based on type
    if (desc.type == YAPI_TYPE_VECTOR) {
        anpCursorItemDescriptionSetVectorAttrs(cursor, kwargs, &desc, pos);
    } else {
        anpCursorItemDescriptionSetRegularAttrs(kwargs, &desc);
    }
    
    // null_ok
    PyObject* null_ok_obj = PyLong_FromLong(desc.nullable);
    if (null_ok_obj == NULL) {
        Py_DECREF(args);
        Py_DECREF(kwargs);
        return NULL;
    }
    PyDict_SetItemString(kwargs, "null_ok", null_ok_obj);
    Py_DECREF(null_ok_obj);
    
    // Create FetchInfo object
    PyObject* fetch_info = PyObject_Call((PyObject*)&anchorPyTypeFetchInfo, args, kwargs);
    
    // Clean up
    Py_DECREF(args);
    Py_DECREF(kwargs);
    
    return fetch_info;
}

static PyObject* anpCursorGetDescription(AnpCursor* cursor, void* unused)
{
    int16_t queryColumns;

    if (!anpCursorIsOpen(cursor)) {
        return NULL;
    }

    if (cursor->hStmt == NULL) {
        Py_RETURN_NONE;
    }
    if (yapiNumResultCols(cursor->hStmt, &queryColumns) != YAPI_SUCCESS) {
        return anpRaiseAndReturnNullException();
    }
    if (queryColumns == 0) {
        Py_RETURN_NONE;
    }

    PyObject* results = PyList_New(queryColumns);
    if (results == NULL) {
        return NULL;
    }

    for (int16_t i = 0; i < queryColumns; i++) {
        PyObject* tuple = anpCursorItemDescription(cursor, i);
        if (tuple != NULL) {
            PyList_SET_ITEM(results, i, tuple);
        } else {
            Py_DECREF(results);
            return NULL;
        }
    }

    return results;
}

/* CUR-009: classify a YapiType into one bind family, so cross-family mixing
 * (numeric / text / binary / time) is rejected instead of silently corrupting
 * the packed or fixed-slot buffer. 0 = unknown. */
static int anpTypeFamilyOf(YapiType type)
{
    if (anpVarIsNativeNumericType(type) || type == YAPI_TYPE_NUMBER ||
        type == YAPI_TYPE_NUMBER_FLOAT || type == YAPI_TYPE_BOOL ||
        type == YAPI_TYPE_INTEGER || type == YAPI_TYPE_BIGINT) {
        return 1;  /* numeric (bool is bound as int32 1/0) */
    }
    switch (type) {
        case YAPI_TYPE_CHAR: case YAPI_TYPE_VARCHAR:
        case YAPI_TYPE_NCHAR: case YAPI_TYPE_NVARCHAR:
        case YAPI_TYPE_CLOB: case YAPI_TYPE_NCLOB:
        case YAPI_TYPE_JSON: case YAPI_TYPE_ROWID: case YAPI_TYPE_BIT:
            return 2;  /* text */
        case YAPI_TYPE_BINARY:
            return 3;  /* binary */
        case YAPI_TYPE_DATE: case YAPI_TYPE_TIMESTAMP:
        case YAPI_TYPE_SHORTTIME: case YAPI_TYPE_DS_INTERVAL:
        case YAPI_TYPE_YM_INTERVAL:
            return 4;  /* time */
        default:
            return 0;
    }
}

static YapiResult anpCursorSetBindVariableHelper(AnpCursor* cursor, unsigned numElements, unsigned arrayPos,
    PyObject* value, AnpVar* oldVar, AnpVar** newVar)
{
    AnpVar* varToSet;
    *newVar = NULL;

    bool isValueVar = anpCheckVar(value);
    if (isValueVar && ((AnpVar*)value)->elements < numElements) {
        PyErr_SetString(PyExc_ValueError, "input Var arraysize is smaller than batch size");
        return YAPI_ERROR;
    }

    if (oldVar != NULL) {
        if (isValueVar) {
            if ((PyObject*)oldVar != value) {
                Py_INCREF(value);
                *newVar = (AnpVar*)value;
            }
            return YAPI_SUCCESS;
        }

        uint32_t bindCostSize;
        YapiType bindType;
        bool needCreateVar = false;
        bool reencodeNumericRows = false;
        bool oldIsLob = anpVarIsLobType(oldVar);
        anpAdjustVarTypeSize(value, &bindCostSize, &bindType);
        bool oldIsNumeric = anpVarIsNativeNumericType(oldVar->dbType) ||
                            oldVar->dbType == YAPI_TYPE_NUMBER;
        bool newIsNumeric = anpVarIsNativeNumericType(bindType) ||
                            bindType == YAPI_TYPE_NUMBER;
        if (cursor->batchSize > 0 && !cursor->connection->useNativeType &&
            oldIsNumeric && newIsNumeric && oldVar->dbType != bindType) {
            /* Keep the legacy native binding for ordinary mixed int/float batches:
             * DOUBLE is the common native representation, so float-to-VARCHAR
             * keeps the old server conversion behavior. Use NUMBER if either
             * value already requires NUMBER or an integer cannot be represented
             * exactly as a double. */
            bool needsNumber = oldVar->dbType == YAPI_TYPE_NUMBER || bindType == YAPI_TYPE_NUMBER;
            if (!needsNumber && PyLong_Check(value)) {
                int overflow = 0;
                long long intValue = PyLong_AsLongLongAndOverflow(value, &overflow);
                if (overflow) {
                    needsNumber = true;
                } else if (PyErr_Occurred()) {
                    return YAPI_ERROR;
                } else if (intValue < -9007199254740992LL || intValue > 9007199254740992LL) {
                    needsNumber = true;
                }
            }
            if (!needsNumber && oldVar->dbType == YAPI_TYPE_BIGINT) {
                for (uint32_t j = 0; j < arrayPos; j++) {
                    if (oldVar->indicator[j] != YAPI_NULL_DATA) {
                        int64_t intValue = ((int64_t*)oldVar->data)[j];
                        if (intValue < -9007199254740992LL || intValue > 9007199254740992LL) {
                            needsNumber = true;
                            break;
                        }
                    }
                }
            }
            bindType = needsNumber ? YAPI_TYPE_NUMBER : YAPI_TYPE_DOUBLE;
            bindCostSize = needsNumber ? sizeof(YapiNumber) : sizeof(double);
            reencodeNumericRows = oldVar->dbType != bindType;
            needCreateVar = reencodeNumericRows;
        }
        if (cursor->batchSize > 0 && cursor->connection->useNativeType &&
            anpVarIsNativeNumericType(bindType)) {
            bindType = YAPI_TYPE_NUMBER;
            bindCostSize = sizeof(YapiNumber);
            if (oldVar->dbType != bindType) {
                /* Only NULL rows can be copied across different layouts. */
                for (uint32_t j = 0; j < arrayPos; j++) {
                    if (oldVar->indicator[j] != YAPI_NULL_DATA) {
                        anpRaiseExceptionFromString(anpNotSupportedException,
                            "cannot mix native numeric and non-numeric batch values");
                        return YAPI_ERROR;
                    }
                }
                needCreateVar = true;
            }
        }
        if (!oldIsLob && (bindCostSize > CONVERT_TO_LOB_SIZE)) {
            needCreateVar = true;
        }

        if ((numElements == 1) && (bindType != oldVar->dbType)) {
            needCreateVar = true;
        }

        size_t totalCost = (size_t)bindCostSize * (size_t)numElements;
        if (!oldIsLob && totalCost > (size_t)INT32_MAX) {
            anpRaiseExceptionFromString(anpProgrammingErrorException,
                "bind buffer size overflow");
            return YAPI_ERROR;
        }
        if (!oldIsLob && ((size_t)oldVar->bufferSize < totalCost)) {
            needCreateVar = true;
        }

        varToSet = oldVar;
        if ((numElements > oldVar->elements) || needCreateVar) {
            // When recreating the var, preserve rows already bound into oldVar;
            // otherwise their indicator/data are dropped and the array bind reads
            // uninitialized memory. This is hit when e.g. the first value of a
            // column is None: the var starts as dbType UNKNOWN/size 1, then the
            // next non-null value forces a rebuild here.
            VarAssist assist = { .isArray = oldVar->isArray, .numElements = numElements,
                .size = bindCostSize, .type = bindType, .bindIn = true};
            *newVar = anpNewVar(cursor, &assist);
            if (!*newVar) {
                return YAPI_ERROR;
            }

            if (reencodeNumericRows) {
                for (uint32_t j = 0; j < arrayPos; j++) {
                    if (oldVar->indicator[j] == YAPI_NULL_DATA) {
                        (*newVar)->indicator[j] = YAPI_NULL_DATA;
                        continue;
                    }
                    PyObject *previousValue = NULL;
                    char *data = oldVar->data + j * oldVar->size;
                    switch (oldVar->dbType) {
                        case YAPI_TYPE_TINYINT: previousValue = PyLong_FromLong(*(int8_t*)data); break;
                        case YAPI_TYPE_SMALLINT: previousValue = PyLong_FromLong(*(int16_t*)data); break;
                        case YAPI_TYPE_INTEGER: previousValue = PyLong_FromLong(*(int32_t*)data); break;
                        case YAPI_TYPE_BIGINT: previousValue = PyLong_FromLongLong(*(int64_t*)data); break;
                        case YAPI_TYPE_UTINYINT: previousValue = PyLong_FromUnsignedLong(*(uint8_t*)data); break;
                        case YAPI_TYPE_USMALLINT: previousValue = PyLong_FromUnsignedLong(*(uint16_t*)data); break;
                        case YAPI_TYPE_UINTEGER: previousValue = PyLong_FromUnsignedLong(*(uint32_t*)data); break;
                        case YAPI_TYPE_UBIGINT: previousValue = PyLong_FromUnsignedLongLong(*(uint64_t*)data); break;
                        case YAPI_TYPE_FLOAT: previousValue = PyFloat_FromDouble(*(float*)data); break;
                        case YAPI_TYPE_DOUBLE: previousValue = PyFloat_FromDouble(*(double*)data); break;
                        case YAPI_TYPE_NUMBER:
                            memcpy((*newVar)->data + j * (*newVar)->size, data, (*newVar)->size);
                            (*newVar)->indicator[j] = oldVar->indicator[j];
                            continue;
                        default:
                            anpRaiseExceptionFromString(anpNotSupportedException,
                                "cannot promote a non-numeric batch value");
                            Py_CLEAR(*newVar);
                            return YAPI_ERROR;
                    }
                    if (previousValue == NULL) {
                        Py_CLEAR(*newVar);
                        return YAPI_ERROR;
                    }
                    int result = anpVarSetValue(cursor->connection->hConn, *newVar, j, previousValue);
                    Py_DECREF(previousValue);
                    if (result < 0) {
                        Py_CLEAR(*newVar);
                        return YAPI_ERROR;
                    }
                }
            } else if (arrayPos > 0) {
                memcpy((*newVar)->indicator, oldVar->indicator, (size_t)arrayPos * sizeof(int32_t));
            }

            if (!reencodeNumericRows && !anpVarIsLobType(*newVar)) {
                // Same layout (non-LOB -> non-LOB): move the packed byte stream.
                if (!oldIsLob && (oldVar->dataOffset > 0)) {
                    memcpy((*newVar)->data, oldVar->data, oldVar->dataOffset);
                    (*newVar)->dataOffset = oldVar->dataOffset;
                }
            } else if (!reencodeNumericRows && !oldIsLob) {
                // CUR-008: migrate already-bound rows into the new LOB var. The
                // old var's layout depends on its own dbType (not the new type):
                //   - text types (CHAR/VARCHAR/NCHAR/NVARCHAR/ROWID/BIT/...):
                //     packed bytes with a '\0' terminator per row;
                //   - BINARY: packed bytes, no terminator;
                //   - fixed-slot numeric/bool: read value via anpVarToPython.
                // The old code assumed text layout for everything and took the
                // terminator flag from the NEW type, causing OOB reads (bool/x)
                // and step drift (binary /* -> "\0xx").
                /* F-4/CUR-011: only UTF-8 packed text is '\0' terminated. NCHAR/NVARCHAR are
                 * UTF-16LE packed (no terminator) and migrate byte-for-byte via
                 * indicator; DATE/TIME/INTERVAL are fixed-slot and cannot migrate. */
                bool oldIsText = (oldVar->dbType == YAPI_TYPE_CHAR || oldVar->dbType == YAPI_TYPE_VARCHAR ||
                                  oldVar->dbType == YAPI_TYPE_ROWID || oldVar->dbType == YAPI_TYPE_BIT);
                bool oldIsNationalText = (oldVar->dbType == YAPI_TYPE_NCHAR || oldVar->dbType == YAPI_TYPE_NVARCHAR);
                bool oldIsBinary = (oldVar->dbType == YAPI_TYPE_BINARY);
                if (oldIsText || oldIsBinary || oldIsNationalText) {
                    bool srcHasTerm = oldIsText;  // only UTF-8 text; NCHAR/NVARCHAR and BINARY are raw
                    uint32_t srcOff = 0;
                    for (uint32_t j = 0; j < arrayPos; j++) {
                        int32_t len = oldVar->indicator[j];
                        if (len < 0) {
                            continue;  // NULL occupies no byte in the old packed buffer
                        }
                        if (yapiLobWrite(cursor->connection->hConn,
                                         *(YapiLobLocator**)((*newVar)->data + j * sizeof(YapiLobLocator*)),
                                         NULL, (uint8_t*)(oldVar->data + srcOff), (uint64_t)len) != YAPI_SUCCESS) {
                            Py_CLEAR(*newVar);
                            return YAPI_ERROR;
                        }
                        srcOff += (uint32_t)len;
                        if (srcHasTerm) {
                            srcOff += 1;
                        }
                    }
                } else {
                    // Fixed-slot numeric/bool/date/time/interval rows: their
                    // packed-value form is non-text, and writing them into a LOB
                    // would corrupt (or crash) the write. Fail fast.
                    anpRaiseExceptionFromString(anpNotSupportedException,
                        "cannot switch to LOB after binding non-text values");
                    Py_CLEAR(*newVar);
                    return YAPI_ERROR;
                }
            }
            varToSet = *newVar;
        }

        if (anpVarSetValue(cursor->connection->hConn, varToSet, arrayPos, value) < 0) {
            return YAPI_ERROR;
        }

        return YAPI_SUCCESS;
    }

    if (isValueVar) {
        Py_INCREF(value);
        *newVar = (AnpVar*)value;
    } else {
        *newVar = anpVarNewByValue(cursor, value, numElements, true);
        if (*newVar == NULL) {
            return YAPI_ERROR;
        }

        if (anpVarSetValue(cursor->connection->hConn, *newVar, arrayPos, value) < 0) {
            Py_CLEAR(*newVar);
            return YAPI_ERROR;
        }
    }

    return YAPI_SUCCESS;
}

YapiResult anpCursorSetBindByPos(AnpCursor* cursor, PyObject* parameters, unsigned numElements, unsigned arrayPos)
{
    Py_ssize_t temp = PySequence_Size(parameters);
    if (temp < 0) {
        return YAPI_ERROR;
    }

    uint32_t numParams = (uint32_t)temp;
    uint32_t origNumParams = 0;
    // check if sql param count
    if (cursor->sqlParamCnt < numParams) {
        anpRaiseExceptionFromString(anpProgrammingErrorException, "too many bind parameters");
        return YAPI_ERROR;
    }
    if (numParams < cursor->sqlParamCnt) {
        char message[128];
        snprintf(message, sizeof(message),
                 "expecting %d bind parameters, got %u", cursor->sqlParamCnt, numParams);
        anpRaiseExceptionFromString(anpProgrammingErrorException, message);
        return YAPI_ERROR;
    }

    if (cursor->bindVariables) {
        uint32_t origBoundByPos = PyList_Check(cursor->bindVariables);
        if (!origBoundByPos) {
            anpRaiseExceptionFromString(anpProgrammingErrorException,
                                        "positional and named binds cannot be intermixed");
            return YAPI_ERROR;
        }
        origNumParams = (uint32_t)PyList_GET_SIZE(cursor->bindVariables);
    } else {
        cursor->bindVariables = PyList_New(numParams);
        if (!cursor->bindVariables) {
            return YAPI_ERROR;
        }
    }

    AnpVar* newVar = NULL;
    for (uint32_t i = 0; i < numParams; i++) {
        PyObject* origVar;
        PyObject* paramValue = PySequence_GetItem(parameters, i);
        if (paramValue == NULL) {
            return YAPI_ERROR;
        }
        if (i < origNumParams) {
            origVar = PyList_GET_ITEM(cursor->bindVariables, i);
            if (origVar == Py_None) {
                origVar = NULL;
            }
        } else {
            origVar = NULL;
        }

        if (anpCursorSetBindVariableHelper(cursor, numElements, arrayPos, paramValue, (AnpVar*)origVar, &newVar) < 0) {
            Py_DECREF(paramValue);
            return YAPI_ERROR;
        }
        Py_DECREF(paramValue);
        if (newVar != NULL) {
            if (i < (uint32_t)PyList_GET_SIZE(cursor->bindVariables)) {
                if (PyList_SetItem(cursor->bindVariables, i, (PyObject*)newVar) < 0) {
                    Py_DECREF(newVar);
                    return YAPI_ERROR;
                }
            } else {
                if (PyList_Append(cursor->bindVariables, (PyObject*)newVar) < 0) {
                    Py_DECREF(newVar);
                    return YAPI_ERROR;
                }
                Py_DECREF(newVar);
            }
        }
    }
    return YAPI_SUCCESS;
}

YapiResult anpCursorSetBindByName(AnpCursor* cursor, PyObject* parameters, unsigned numElements, unsigned arrayPos)
{
    if (cursor->bindVariables) {
        uint32_t origBoundByPos = PyList_Check(cursor->bindVariables);
        if (origBoundByPos) {
            anpRaiseExceptionFromString(anpProgrammingErrorException, "positional and named binds cannot be intermixed");
            return YAPI_ERROR;
        }
    } else {
        cursor->bindVariables = PyDict_New();
        if (!cursor->bindVariables) {
            return YAPI_ERROR;
        }
    }

    AnpVar* newVar;
    Py_ssize_t  pos = 0;
    PyObject*   key;
    PyObject*   value;

    while (PyDict_Next(parameters, &pos, &key, &value)) {
        PyObject* oldVar = PyDict_GetItem(cursor->bindVariables, key);
        if (anpCursorSetBindVariableHelper(cursor, numElements, arrayPos, value, (AnpVar*)oldVar, &newVar) < 0) {
            return YAPI_ERROR;
        }
        if (newVar != NULL) {
            if (PyDict_SetItem(cursor->bindVariables, key, (PyObject*)newVar) < 0) {
                Py_DECREF(newVar);
                return YAPI_ERROR;
            }
            Py_DECREF(newVar);
        }
    }
    return 0;
}

YapiResult anpCursorSetBindVariables(AnpCursor* cursor, PyObject* parameters, uint32_t numElements, unsigned arrayPos)
{
    if (PySequence_Check(parameters)) {
        return anpCursorSetBindByPos(cursor, parameters, numElements, arrayPos);
    } else {
        return anpCursorSetBindByName(cursor, parameters, numElements, arrayPos);
    }
}

void anpGetColumnSize(YapiColumnDesc* desc, uint32_t* bindSize, uint32_t maxCharsetRatio)
{
    switch (desc->type) {
        case YAPI_TYPE_CHAR:
        case YAPI_TYPE_VARCHAR:
            *bindSize = codSizeAlign4(desc->size) * maxCharsetRatio + 1;
            break;
        case YAPI_TYPE_NCHAR:
        case YAPI_TYPE_NVARCHAR:
            *bindSize = codSizeAlign4(desc->size) + 1;
            break;

        case YAPI_TYPE_BINARY:
            *bindSize = codSizeAlign4(desc->size);
            break;

        case YAPI_TYPE_DATE:
            *bindSize = 32;
            break;

        case YAPI_TYPE_TIMESTAMP:
        case YAPI_TYPE_TIMESTAMP_TZ:
        case YAPI_TYPE_TIMESTAMP_LTZ:
            *bindSize = 64;
            break;
        
        case YAPI_TYPE_YM_INTERVAL:
            *bindSize = 15;
            break;

        case YAPI_TYPE_DS_INTERVAL:
            *bindSize = 32;
            break;

        case YAPI_TYPE_TINYINT:
            *bindSize = 5;
            break;

        case YAPI_TYPE_SMALLINT:
            *bindSize = 8;
            break;

        case YAPI_TYPE_INTEGER:
            *bindSize = 12;
            break;

        case YAPI_TYPE_BIGINT:
        case YAPI_TYPE_FLOAT:
        case YAPI_TYPE_DOUBLE:
            *bindSize = 21;
            break;

        case YAPI_TYPE_NUMBER:
        case YAPI_TYPE_NUMBER_FLOAT:
            *bindSize = codSizeAlign4(desc->precision + 8);;
            break;

        case YAPI_TYPE_BIT:
            *bindSize = desc->size + 1;
            break;

        case YAPI_TYPE_ROWID:
            *bindSize = 44;
            break;

        case YAPI_TYPE_BLOB:
        case YAPI_TYPE_CLOB:
        case YAPI_TYPE_NCLOB:
        case YAPI_TYPE_JSON:
            *bindSize = -1;
            break;
        case YAPI_TYPE_VECTOR:
            *bindSize = sizeof(YapiVector*);
            break;
        default:
            *bindSize = 20;
            break;
    }
}

YapiResult anpCursorPerformBind(AnpCursor* cursor)
{
    PyObject * key, *var;
    Py_ssize_t pos;

    cursor->setInputSizes = 0;

    if (!cursor->bindVariables) {
        return YAPI_SUCCESS;
    }

    if (PyDict_Check(cursor->bindVariables)) {
        pos = 0;
        while (PyDict_Next(cursor->bindVariables, &pos, &key, &var)) {
            if (anpBindVar((AnpVar*)var, cursor, key, 1) < 0) {
                return YAPI_ERROR;
            }
        }
        return YAPI_SUCCESS;
    }

    for (int i = 0; i < PyList_GET_SIZE(cursor->bindVariables); i++) {
        var = PyList_GET_ITEM(cursor->bindVariables, i);
        if (var != Py_None) {
            if (anpBindVar((AnpVar*)var, cursor, NULL, i + 1) < 0) {
                return YAPI_ERROR;
            }
        }
    }
    return YAPI_SUCCESS;
}

static int anpCursorPerformDefine(AnpCursor* cursor, uint32_t numQueryColumns)
{
    if (cursor->fetchVariables != NULL) {
        return 0;
    }

    cursor->fetchVariables = PyList_New(numQueryColumns);
    if (cursor->fetchVariables == NULL) {
        return -1;
    }

    uint32_t pos;
    YapiColumnDesc queryInfo;
    cursor->fetchArraySize = cursor->arraySize;
    for (pos = 0; pos < numQueryColumns; pos++) {
        if (yapiDescribeCol2(cursor->hStmt, pos, &queryInfo) != YAPI_SUCCESS) {
            return anpRaiseAndReturnIntException();
        }

        if ((queryInfo.type > YAPI_TYPE_CURSOR) && (queryInfo.type != YAPI_TYPE_NUMBER_FLOAT) && (queryInfo.type != YAPI_TYPE_JSON) && (queryInfo.type != YAPI_TYPE_VECTOR)) {
            anpRaiseExceptionFromString(anpNotSupportedException, "unsupported binding type");
            return -1;
        }

        uint32_t maxCharsetRatio = 1;
        yapiGetConnAttr(cursor->connection->hConn, YAPI_ATTR_MAX_CHARSET_RATIO, &maxCharsetRatio, sizeof(uint32_t), NULL);

        uint32_t size;
        anpGetColumnSize(&queryInfo, &size, maxCharsetRatio);

        VarAssist assist = {.numElements = cursor->fetchArraySize, .type = queryInfo.type,
            .size = size, .isArray = false, .bindIn = false, .isQueryColumn = true};
        AnpVar* var = anpNewVar(cursor, &assist);
        if (var == NULL) {
            return -1;
        }

        // For VECTOR type, set the vector format from column metadata
        if (queryInfo.type == YAPI_TYPE_VECTOR) {
            var->typeData.vectorFormat = (YapiVectorFormat)queryInfo.vector.format;
        }

        PyList_SET_ITEM(cursor->fetchVariables, pos, (PyObject*)var);

        if (yapiBindColumn(cursor->hStmt, pos, var->transType, var->data, size, var->indicator) != YAPI_SUCCESS) {
            return anpRaiseAndReturnIntException();
        }
    }
    return 0;
}

static int anpTryReleaseLobLoc(AnpCursor* cursor)
{
    /* Temporary LOBs now live for the whole var lifecycle (released in
     * anpVarFree / anpVar.free()). Do NOT free them here after execute/
     * executemany - the bound var may still be read via getvalue(), and
     * freeing the locator early leaves a dangling locator (use-after-free,
     * VAR-005). */
    (void)cursor;
    return 0;
}

int yaspyGetDbTypeFromPyType(PyObject *type, YapiType *dbType) 
{
    int status = PyObject_IsInstance(type, (PyObject*)&yasPyTypeApiType);
    if (status < 0) {
        return -1;
    }

    if (status == 1) {
        yaspyApiType *apiType = (yaspyApiType*)type;
        *dbType = apiType->defaultDbType;
        return 0;
    }

    // support python native type convert to db type
    if (PyType_Check(type)) {
        PyTypeObject* t = (PyTypeObject*)type;
        if (t == Py_TYPE(Py_None)) {
            *dbType = YAPI_TYPE_UNKNOWN;
        } else if (t == &PyBool_Type) {
            *dbType = YAPI_TYPE_BOOL;
        } else if (t == &PyUnicode_Type) {
            *dbType = YAPI_TYPE_VARCHAR;
        } else if (t == &PyBytes_Type) {
            *dbType = YAPI_TYPE_BINARY;
        } else if (t == &PyLong_Type) {
            *dbType = YAPI_TYPE_BIGINT;
        } else if (t == &PyFloat_Type) {
            *dbType = YAPI_TYPE_DOUBLE;
        } else if (t == anpPyTypeDateTime){
            *dbType = YAPI_TYPE_TIMESTAMP;
        } else if (t == anpPyTypeDate) {
            *dbType = YAPI_TYPE_DATE;
        } else if (t == anpPyTypeTime) {
            *dbType = YAPI_TYPE_SHORTTIME;
        } else if (t == anpPyTypeDecimal) {
            *dbType = YAPI_TYPE_NUMBER;
        } else if (t == anpPyTypeTimeDelta) {
            *dbType = YAPI_TYPE_DS_INTERVAL;
        } else if (t == &PyList_Type || t == &PyDict_Type) {
            *dbType = YAPI_TYPE_JSON;
        } else if (t == anpPyTypeArray) {
            *dbType = YAPI_TYPE_VECTOR;
        } else {
            PyErr_SetString(PyExc_TypeError, "unsupported python type to convert to db type");
            return -1;
        }
        return 0;
    } 

    PyErr_SetString(PyExc_TypeError, "expecting dbapi type or python type");
    return -1;
}

static int getDefaultTypeSize(YapiType type)
{
    int typeSize = 0;
    switch (type)
    {
        case YAPI_TYPE_BOOL:
            typeSize = 1;
            break;
        case YAPI_TYPE_TINYINT:
        case YAPI_TYPE_SMALLINT:
        case YAPI_TYPE_INTEGER:
        case YAPI_TYPE_BIGINT:
        case YAPI_TYPE_FLOAT:
        case YAPI_TYPE_DOUBLE:
        case YAPI_TYPE_DATE:
        case YAPI_TYPE_SHORTTIME:
        case YAPI_TYPE_DS_INTERVAL:
        case YAPI_TYPE_BIT:
            typeSize = 8;
            break;
        case YAPI_TYPE_TIMESTAMP:
            typeSize = 12;
            break;
        case YAPI_TYPE_NUMBER:
            typeSize = 40;
            break;
        case YAPI_TYPE_CHAR:
        case YAPI_TYPE_VARCHAR:
        case YAPI_TYPE_NCHAR:
        case YAPI_TYPE_NVARCHAR:
        case YAPI_TYPE_BINARY:
            typeSize = 8000;
            break;
        case YAPI_TYPE_ROWID:
            typeSize = 44;
            break;
        case YAPI_TYPE_JSON:
            typeSize = CONVERT_TO_LOB_SIZE;
            break;
        case YAPI_TYPE_UNKNOWN:
            typeSize = 1;
            break;
        case YAPI_TYPE_YM_INTERVAL:
            typeSize = 128;
            break;
        case YAPI_TYPE_VECTOR:
            typeSize = sizeof(YapiVector*);
            break;
        default:
            typeSize = -1;
            break;
    }

    return typeSize;
}

// create an anpVar for binding out parameter
static PyObject* yaspyCursorVar(AnpCursor* cursor, PyObject* args, PyObject* keywordArgs)
{
    //add a arg for input/output ?
    static char *keywordList[] = { "typ", "size", "arraysize", NULL};
    PyObject *type;

    int size = 0;
    int arraySize = 1;
    if (!PyArg_ParseTupleAndKeywords(args, keywordArgs, "O|ii", keywordList, &type, &size, &arraySize)) {
        return NULL;
    }

    YapiType dbType = YAPI_TYPE_UNKNOWN;
    if (yaspyGetDbTypeFromPyType(type, &dbType) < 0) {
        return NULL;
    }

    if (size == 0) {
        size = getDefaultTypeSize(dbType);
    }
    VarAssist assist = {.numElements = arraySize, .type = dbType, .size = size, .isArray = false, .bindIn = false};
    AnpVar *var = anpNewVar(cursor, &assist);
    if (var == NULL) {
        // VAR-013: anpNewVar returns NULL on failure (e.g. LOB descriptor alloc);
        // propagate the exception, do not dereference var.
        return NULL;
    }
    var->bindDir = YAPI_PARAM_OUTPUT;
    if (dbType == YAPI_TYPE_NCHAR || dbType == YAPI_TYPE_NVARCHAR || dbType == YAPI_TYPE_JSON ||
        dbType == YAPI_TYPE_NUMBER || dbType == YAPI_TYPE_YM_INTERVAL || dbType == YAPI_TYPE_ROWID ||
        dbType == YAPI_TYPE_BIT) {
        var->dbType = YAPI_TYPE_VARCHAR;
    }

    return (PyObject*)var;
}

static void resetBindAnpVars(AnpCursor* cursor)
{
    if (cursor->bindVariables == NULL) {
        return;
    }

    bool isList = PyList_Check(cursor->bindVariables);
    if (isList) {
        uint32_t bindVarsCnt = (uint32_t)PyList_GET_SIZE(cursor->bindVariables);
        for (uint32_t i = 0; i < bindVarsCnt; i++) {
            PyObject* origVar = PyList_GET_ITEM(cursor->bindVariables, i);
            if ((origVar == NULL) || (origVar == Py_None)) {
                continue;
            }

            ((AnpVar*)origVar)->dataOffset = 0;
        }
    }

    bool isDict = PyDict_Check(cursor->bindVariables);
    if (isDict) {
        Py_ssize_t pos = 0;
        PyObject*  key;
        PyObject*  value;

        while (PyDict_Next(cursor->bindVariables, &pos, &key, &value)) {
            PyObject* origVar = PyDict_GetItem(cursor->bindVariables, key);
            if ((origVar == NULL) || (origVar == Py_None)) {
                continue;
            }
            ((AnpVar*)origVar)->dataOffset = 0;
        }
    }

}

static int anpCursorValidateBatchBindValue(PyObject *types, PyObject *key,
                                            PyObject *value)
{
    int family = 0;  /* 1 = numeric, 2 = text, 3 = binary, 4 = time */
    if (value == Py_None) {
        return 0;
    }
    if (anpCheckVar(value)) {
        family = anpTypeFamilyOf(((AnpVar*)value)->dbType);
    } else if (PyUnicode_Check(value)) {
        family = 2;
    } else if (PyBool_Check(value)) {
        family = 1;
    } else if (PyBytes_Check(value) || PyByteArray_Check(value)) {
        family = 3;
    } else if ((anpPyTypeDateTime != NULL && PyObject_TypeCheck(value, anpPyTypeDateTime)) ||
               (anpPyTypeDate != NULL && PyObject_TypeCheck(value, anpPyTypeDate)) ||
               (anpPyTypeTime != NULL && PyObject_TypeCheck(value, anpPyTypeTime)) ||
               (anpPyTypeTimeDelta != NULL && PyObject_TypeCheck(value, anpPyTypeTimeDelta))) {
        family = 4;
    } else if (PyLong_Check(value) || PyFloat_Check(value) ||
               (anpPyTypeDecimal != NULL &&
                PyObject_TypeCheck(value, anpPyTypeDecimal))) {
        family = 1;
    }
    if (family == 0) {
        return 0;
    }

    PyObject *oldFamily = PyDict_GetItemWithError(types, key);
    if (oldFamily != NULL) {
        long oldValue = PyLong_AsLong(oldFamily);
        if (oldValue < 0 && PyErr_Occurred()) {
            return -1;
        }
        if (oldValue != family) {
            anpRaiseExceptionFromString(anpNotSupportedException,
                "cannot mix numeric and string values in one executemany bind column");
            return -1;
        }
        return 0;
    }
    if (PyErr_Occurred()) {
        return -1;
    }

    PyObject *familyObject = PyLong_FromLong(family);
    if (familyObject == NULL) {
        return -1;
    }
    int result = PyDict_SetItem(types, key, familyObject);
    Py_DECREF(familyObject);
    return result;
}

static int anpCursorValidateBatchBindTypes(PyObject *parameters)
{
    PyObject *types = PyDict_New();
    if (types == NULL) {
        return -1;
    }

    Py_ssize_t rowCount = PyList_GET_SIZE(parameters);
    for (Py_ssize_t row = 0; row < rowCount; row++) {
        PyObject *values = PyList_GET_ITEM(parameters, row);
        if (PyDict_Check(values)) {
            Py_ssize_t pos = 0;
            PyObject *key, *value;
            while (PyDict_Next(values, &pos, &key, &value)) {
                if (anpCursorValidateBatchBindValue(types, key, value) < 0) {
                    Py_DECREF(types);
                    return -1;
                }
            }
        } else if (PySequence_Check(values)) {
            Py_ssize_t valueCount = PySequence_Size(values);
            if (valueCount < 0) {
                Py_DECREF(types);
                return -1;
            }
            for (Py_ssize_t i = 0; i < valueCount; i++) {
                PyObject *key = PyLong_FromSsize_t(i);
                PyObject *value = PySequence_GetItem(values, i);
                if (key == NULL || value == NULL) {
                    Py_XDECREF(key);
                    Py_XDECREF(value);
                    Py_DECREF(types);
                    return -1;
                }
                int result = anpCursorValidateBatchBindValue(types, key, value);
                Py_DECREF(key);
                Py_DECREF(value);
                if (result < 0) {
                    Py_DECREF(types);
                    return -1;
                }
            }
        }
    }

    Py_DECREF(types);
    return 0;
}

static int anpInternalPrepare(AnpCursor* cursor, PyObject *sqlStr, PyObject* execArgs)
{
    const char* sql = PyUnicode_AsUTF8(sqlStr);
    if (!sql) {
        cursor->isFail = 1;
        anpRaiseExceptionFromString(anpProgrammingErrorException, "invalid sql statement");
        return -1;
    }
    if (sqlStr == cursor->statment && !cursor->isFail) {
        sqlStr = cursor->statment;
        if (execArgs && (!cursor->bindVariables ||
                         ((PySequence_Check(cursor->bindVariables) ^ PySequence_Check(execArgs)) ||
                          (PyDict_Check(cursor->bindVariables) ^ PyDict_Check(execArgs))))) {
            Py_CLEAR(cursor->bindVariables);
        }
        return 0;
    }

    Py_CLEAR(cursor->statment);
    Py_XINCREF(sqlStr);
    cursor->statment = sqlStr;
    Py_CLEAR(cursor->fetchVariables);
    Py_CLEAR(cursor->bindVariables);
    cursor->sqlParamCnt = 0;

    int status;
    int32_t sqlLen = (int32_t)strlen(sql);
    if (yapiGetSqlParamCount(sql, sqlLen, &cursor->sqlParamCnt) != YAPI_SUCCESS) {
        cursor->isFail = 1;
        return anpRaiseAndReturnIntException();
    }
    Py_BEGIN_ALLOW_THREADS
        if (cursor->hStmt != NULL) {
            yapiReleaseStmt(cursor->hStmt);
            cursor->hStmt = NULL;
        }
        status = yapiPrepare(cursor->connection->hConn, sql, sqlLen, &cursor->hStmt);
    Py_END_ALLOW_THREADS
    if (status != YAPI_SUCCESS) {
        cursor->isFail = 1;
        return anpRaiseAndReturnIntException();
    }

    int32_t len;
    if (yapiGetStmtAttr(cursor->hStmt, YAPI_ATTR_SQLTYPE, &cursor->sqlType, sizeof(cursor->sqlType), &len) != YAPI_SUCCESS) {
        return anpRaiseAndReturnIntException();
    }

    return 0;
}

static PyObject* anpCursorExecuteInner(AnpCursor* cursor, PyObject* args, PyObject* keywordArgs);

static PyObject* anpCursorExecute(AnpCursor* cursor, PyObject* args, PyObject* keywordArgs)
{
    PyObject* result;
    /* GIL-001: reject concurrent use of the same cursor. */
    if (cursor->busy) {
        anpRaiseExceptionFromString(anpInterfaceErrorException, "cursor is already executing");
        return NULL;
    }
    cursor->busy = 1;
    /* GIL-002/003: serialize the connection's round-trip so two cursors on one
     * connection (or a concurrent close) cannot interleave inside the no-GIL
     * yapi window. */
    if (cursor->connection != NULL && cursor->connection->lock != NULL) {
        Py_BEGIN_ALLOW_THREADS
        PyThread_acquire_lock(cursor->connection->lock, 1);  /* release GIL while waiting */
        Py_END_ALLOW_THREADS
    }
    result = anpCursorExecuteInner(cursor, args, keywordArgs);
    if (cursor->connection != NULL && cursor->connection->lock != NULL) {
        PyThread_release_lock(cursor->connection->lock);
    }
    cursor->busy = 0;
    return result;
}

static PyObject* anpCursorExecuteInner(AnpCursor* cursor, PyObject* args, PyObject* keywordArgs)
{
    PyObject *sqlStr, *execArgs;
    int16_t  numQueryColumns;
    int       status;

    cursor->batchSize = 0;
    Py_CLEAR(cursor->numberBindVariables);
    execArgs = NULL;
    if (!PyArg_ParseTuple(args, "O|O", &sqlStr, &execArgs)) {
        return NULL;
    }

    if (execArgs && keywordArgs) {
        if (PyDict_Size(keywordArgs) == 0) {
            keywordArgs = NULL;
        } else {
            return anpRaiseExceptionFromString(anpInterfaceErrorException,
                                               "expecting argument or keyword arguments, not both");
        }
    }
    if (keywordArgs) {
        execArgs = keywordArgs;
    }
    if (execArgs) {
        if (!PyDict_Check(execArgs) && !PySequence_Check(execArgs)) {
            PyErr_SetString(PyExc_TypeError, "expecting a dictionary, sequence or keyword args");
            return NULL;
        }
    }

    if (!anpCursorIsOpen(cursor)) {
        return NULL;
    }

    if (anpInternalPrepare(cursor, sqlStr, execArgs) < 0) {
        return NULL;
    }

    if (yapiNumResultCols(cursor->hStmt, &numQueryColumns) != YAPI_SUCCESS) {
        return anpRaiseAndReturnNullException();
    }

    resetBindAnpVars(cursor);
    if (execArgs && anpCursorSetBindVariables(cursor, execArgs, 1, 0) < 0) {
        cursor->isFail = 1;
        return PyErr_Occurred() ? NULL : anpRaiseAndReturnNullException();
    }

    /* CUR-006: a previous executemany left YAPI_ATTR_PARAMSET_SIZE > 1; single
     * execute must reset it to 1 so it only runs one parameter set (and never
     * replays stale rows of the previous batch). */
    {
        uint32_t paramSetSize = 1;
        if (yapiSetStmtAttr(cursor->hStmt, YAPI_ATTR_PARAMSET_SIZE, &paramSetSize, sizeof(uint32_t)) != YAPI_SUCCESS) {
            return anpRaiseAndReturnNullException();  /* F-3: not a bare NULL */
        }
    }

    if (anpCursorPerformBind(cursor) != YAPI_SUCCESS) {
        return NULL;
    }

    Py_BEGIN_ALLOW_THREADS
        status = yapiExecute(cursor->hStmt);
    Py_END_ALLOW_THREADS
    if (status != YAPI_SUCCESS) {
        cursor->isFail = 1;
        return anpRaiseAndReturnNullException();
    }

    cursor->isFail = 0;
    if (anpTryReleaseLobLoc(cursor) < 0)
    {
        return anpRaiseAndReturnNullException();
    }

    if (numQueryColumns == 0) {
        if (cursor->sqlType >= YAPI_SQLTYPE_CREATE_DATABASE) {
            cursor->rowCount = 0;
            Py_RETURN_NONE;
        }
        int32_t len;
        if (yapiGetStmtAttr(cursor->hStmt, YAPI_ATTR_ROWS_AFFECTED, &cursor->rowCount, sizeof(uint64_t), &len)
            != YAPI_SUCCESS) {
            return anpRaiseAndReturnNullException();
        }
        Py_RETURN_NONE;
    } else {
        cursor->rowCount = 0;
    }

    if (numQueryColumns <= 0) {
        Py_RETURN_NONE;
    }

    if (anpCursorPerformDefine(cursor, numQueryColumns) >= 0) {
        Py_INCREF(cursor);
        return (PyObject*)cursor;
    }
    return NULL;
}

static PyObject* anpCursorClose(AnpCursor* cursor, PyObject* args)
{
    if (!anpCursorIsOpen(cursor)) {
        return NULL;
    }
    /* F-2/GIL-004: reject a concurrent close while execute is in flight, and
     * serialize the hStmt release with the connection lock so it never frees a
     * statement that an execute (inside its no-GIL window) is still using. */
    if (cursor->busy) {
        anpRaiseExceptionFromString(anpInterfaceErrorException, "cursor is executing");
        return NULL;
    }
    if (cursor->connection != NULL && cursor->connection->lock != NULL) {
        Py_BEGIN_ALLOW_THREADS
        PyThread_acquire_lock(cursor->connection->lock, 1);
        Py_END_ALLOW_THREADS
    }

    anpConnectionUnregisterCursor(cursor->connection, cursor);
    if (cursor->hStmt != NULL) {
        yapiReleaseStmt(cursor->hStmt);
        cursor->hStmt = NULL;
    }
    cursor->isOpen = false;
    cursor->rowCount = (uint64_t)-1;  // DB-API: rowcount is -1 after close (unknown)

    if (cursor->connection != NULL && cursor->connection->lock != NULL) {
        PyThread_release_lock(cursor->connection->lock);
    }
    Py_RETURN_NONE;
}

static PyObject* anpCursorCreateRow(AnpCursor* cursor, uint32_t pos)
{
    PyObject * tuple, *item;
    Py_ssize_t i;

    cursor->rowCount++;

    Py_ssize_t numItems = PyList_GET_SIZE(cursor->fetchVariables);
    tuple = PyTuple_New(numItems);
    if (!tuple) {
        return NULL;
    }

    for (i = 0; i < numItems; i++) {
        AnpVar* var = (AnpVar*)PyList_GET_ITEM(cursor->fetchVariables, i);
        if (anpVarIsLobType(var)) {
            Py_CLEAR(var->typeData.lobCacheObj);
        }
        item = anpVarGetSingleValue(var->connection->hConn, var, pos);
        if (item == NULL) {
            Py_DECREF(tuple);
            return NULL;
        }

        PyTuple_SET_ITEM(tuple, i, item);
    }

    return tuple;
}

static YapiResult anpCursorCheck(AnpCursor* cursor)
{
    if (!anpCursorIsOpen(cursor)) {
        return YAPI_ERROR;
    }
    if (cursor->fetchVariables == NULL) {
        anpRaiseExceptionFromString(anpInterfaceErrorException, "not a query");
        return YAPI_ERROR;
    }
    return YAPI_SUCCESS;
}

static PyObject* anpCursorFetchOne(AnpCursor* cursor, PyObject* args)
{
    YapiResult ret;
    if (anpCursorCheck(cursor) != YAPI_SUCCESS) {
        return NULL;
    }
    
    uint32_t rows;
    Py_BEGIN_ALLOW_THREADS
    ret = yapiFetch(cursor->hStmt, &rows);
    Py_END_ALLOW_THREADS
    if (ret != YAPI_SUCCESS) {
        return anpRaiseAndReturnNullException();
    }
    if (rows > 0) {
        return anpCursorCreateRow(cursor, 0);
    }

    Py_RETURN_NONE;
}

static PyObject* anpCursorCallProc(AnpCursor* cursor, PyObject* args)
{
    const char* procName;
    PyObject*   params = NULL;

    if (!PyArg_ParseTuple(args, "s|O", &procName, &params)) {
        return NULL;
    }

    // CUR-004: whitelist the procedure name before embedding it in SQL.
    for (const char* p = procName; *p != '\0'; p++) {
        if (!((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
              (*p >= '0' && *p <= '9') || *p == '_' || *p == '.' || *p == '$' || *p == '#')) {
            return anpRaiseExceptionFromString(anpProgrammingErrorException,
                "callproc procedure name contains invalid characters");
        }
    }

    Py_ssize_t paramCount = 0;
    if (params) {
        if (PyUnicode_Check(params) || PyBytes_Check(params)) {
            // F2: a str/bytes is also a sequence; reject it explicitly so the
            // caller gets ProgrammingError instead of a misleading server error.
            return anpRaiseExceptionFromString(anpProgrammingErrorException,
                "callproc parameters must be a sequence, not a string");
        }
        if (!PySequence_Check(params)) {
            // CUR-001: fail with an exception instead of returning NULL silently
            return anpRaiseExceptionFromString(anpProgrammingErrorException,
                "callproc parameters must be a sequence");
        }
        paramCount = PySequence_Size(params);
        if (paramCount < 0) {
            return NULL;
        }
    }

    // CUR-003: build "?,?,..." into an exactly sized heap buffer (no strcat overflow)
    size_t plistLen = (paramCount == 0) ? 0 : (size_t)(1 + (paramCount - 1) * 2);
    char* paramListStr = (char*)PyMem_Malloc(plistLen + 1);
    if (paramListStr == NULL) {
        return PyErr_NoMemory();
    }
    char* w = paramListStr;
    for (Py_ssize_t i = 0; i < paramCount; i++) {
        if (i > 0) *w++ = ',';
        *w++ = '?';
    }
    *w = '\0';

    // CUR-004: build SQL with a precisely sized buffer + snprintf
    size_t procLen = strlen(procName);
    if (procLen > SIZE_MAX - 15 - plistLen) {
        PyMem_Free(paramListStr);
        return anpRaiseExceptionFromString(anpProgrammingErrorException, "callproc procedure name too long");
    }
    size_t needed = 14 + procLen + plistLen + 1;
    char* sql = (char*)PyMem_Malloc(needed);
    if (sql == NULL) {
        PyMem_Free(paramListStr);
        return PyErr_NoMemory();
    }
    int written = snprintf(sql, needed, "begin %s(%s); end;", procName, paramListStr);
    PyMem_Free(paramListStr);
    if (written < 0 || (size_t)written >= needed) {
        PyMem_Free(sql);
        return anpRaiseExceptionFromString(anpProgrammingErrorException, "callproc SQL too long");
    }

    PyObject* argsTuple = PyTuple_New(2);
    if (!argsTuple) {
        PyMem_Free(sql);
        return anpRaiseAndReturnNullException();
    }
    PyObject* unicode = PyUnicode_FromString(sql);
    PyMem_Free(sql);
    if (unicode == NULL) {
        Py_DECREF(argsTuple);
        return NULL;
    }
    PyTuple_SET_ITEM(argsTuple, 0, unicode);
    Py_XINCREF(params);
    PyTuple_SET_ITEM(argsTuple, 1, params);
    if (!anpCursorExecute(cursor, argsTuple, NULL)) {
        Py_DECREF(argsTuple);
        return NULL;
    }
    Py_DECREF(argsTuple);

    PyObject* result = PyList_New(0);
    if (!result) {
        return NULL;
    }
    if (!cursor->bindVariables) {
        return result;
    }
    Py_ssize_t size = PyList_GET_SIZE(cursor->bindVariables);
    AnpVar* bindVar = NULL;
    PyObject* value = NULL;
    for (uint32_t i = 0; i < size; i++) {
        bindVar = (AnpVar*)PyList_GET_ITEM(cursor->bindVariables, i);
        value = anpVarGetSingleValue(bindVar->connection->hConn, bindVar, 0);
        // CUR-005: guard against a NULL value before appending
        if (value == NULL) {
            Py_DECREF(result);
            return NULL;
        }
        if (PyList_Append(result, value)) {
            Py_DECREF(value);
            Py_DECREF(result);
            return NULL;
        }
        Py_DECREF(value);
    }
    return result;
}

static PyObject* anpCursorExecuteManyInner(AnpCursor* cursor, PyObject* args, PyObject* keywordArgs);

static PyObject* anpCursorExecuteMany(AnpCursor* cursor, PyObject* args, PyObject* keywordArgs)
{
    PyObject* result;
    if (cursor->busy) {
        anpRaiseExceptionFromString(anpInterfaceErrorException, "cursor is already executing");
        return NULL;
    }
    cursor->busy = 1;
    if (cursor->connection != NULL && cursor->connection->lock != NULL) {
        Py_BEGIN_ALLOW_THREADS
        PyThread_acquire_lock(cursor->connection->lock, 1);  /* release GIL while waiting */
        Py_END_ALLOW_THREADS
    }
    result = anpCursorExecuteManyInner(cursor, args, keywordArgs);
    if (cursor->connection != NULL && cursor->connection->lock != NULL) {
        PyThread_release_lock(cursor->connection->lock);
    }
    cursor->busy = 0;
    return result;
}

static PyObject* anpCursorExecuteManyInner(AnpCursor* cursor, PyObject* args, PyObject* keywordArgs)
{
    PyObject *sqlStr;
    PyObject *execArgs;
    int batchErrorsEnabled = 0;
    int arrayDMLRowCountsEnabled = 0;
    static char *keywordList[] = { "statement", "parameters", "batcherrors",
            "arraydmlrowcounts", NULL };
    if (!PyArg_ParseTupleAndKeywords(args, keywordArgs, "OO|ii", keywordList, 
    &sqlStr, &execArgs, &batchErrorsEnabled, &arrayDMLRowCountsEnabled)) {
        PyErr_SetString(PyExc_TypeError, "parameters should be a list of sequences/dictionaries "
                "or an integer specifying the number of times to execute "
                "the statement");
        return NULL;
    }

    if (!PyList_Check(execArgs)) {
        anpRaiseExceptionFromString(anpProgrammingErrorException, "invalid argument type");
        return NULL;
    }

    if (!anpCursorIsOpen(cursor)) {
        return NULL;
    }

    if (PyList_GET_SIZE(execArgs) == 0) {
        /* VAR-018: empty parameter sequence is a legal no-op (match Oracle).
         * Note executemany(sql, [[]]) still has one row and follows the
         * normal path. */
        cursor->rowCount = 0;
        Py_RETURN_NONE;
    }

    if (anpCursorValidateBatchBindTypes(execArgs) < 0) {
        return NULL;
    }

    int16_t  numQueryColumns;
    int       status;

    cursor->batchSize = (uint32_t)PyList_GET_SIZE(execArgs);
    Py_CLEAR(cursor->numberBindVariables);
    if (anpInternalPrepare(cursor, sqlStr, execArgs) < 0) {
        return NULL;
    }

    if (yapiNumResultCols(cursor->hStmt, &numQueryColumns) != YAPI_SUCCESS) {
        return anpRaiseAndReturnNullException();
    }

    resetBindAnpVars(cursor);
    PyObject *rowParameter;
    uint32_t paramRowCnt = (uint32_t) PyList_GET_SIZE(execArgs);
    for (uint32_t i = 0; i < paramRowCnt; i++) {
        rowParameter = PyList_GET_ITEM(execArgs, i);
        if (!PyDict_Check(rowParameter) && !PySequence_Check(rowParameter)) {
            return anpRaiseExceptionFromString(anpInterfaceErrorException, "expecting a list of dictionaries or sequences");
        }
        
        if (anpCursorSetBindVariables(cursor, rowParameter, paramRowCnt, i) < 0) {
            cursor->isFail = 1;
            return PyErr_Occurred() ? NULL : anpRaiseAndReturnNullException();
        }
    }

    if (yapiSetStmtAttr(cursor->hStmt, YAPI_ATTR_PARAMSET_SIZE, &paramRowCnt, sizeof(uint32_t)) != YAPI_SUCCESS) {
        return anpRaiseAndReturnNullException();  /* F-3 */
    }

    if (anpCursorPerformBind(cursor) != YAPI_SUCCESS) {
        return NULL;
    }

    Py_BEGIN_ALLOW_THREADS
        status = yapiExecute(cursor->hStmt);
    Py_END_ALLOW_THREADS
    if (status != YAPI_SUCCESS) {
        cursor->isFail = 1;
        return anpRaiseAndReturnNullException();
    }

    cursor->isFail = 0;
    if (anpTryReleaseLobLoc(cursor) < 0)
    {
        return anpRaiseAndReturnNullException();
    }

    if (numQueryColumns == 0) {
        if (cursor->sqlType >= YAPI_SQLTYPE_CREATE_DATABASE) {
            cursor->rowCount = 0;
            Py_RETURN_NONE;
        }
        int32_t len;
        if (yapiGetStmtAttr(cursor->hStmt, YAPI_ATTR_ROWS_AFFECTED, &cursor->rowCount, sizeof(uint64_t), &len)
            != YAPI_SUCCESS) {
            return anpRaiseAndReturnNullException();
        }
        Py_RETURN_NONE;
    } else {
        cursor->rowCount = 0;
    }

    Py_RETURN_NONE;
}

static PyObject* anpCursorFetch(AnpCursor* cursor, uint32_t fetchRows)
{
    PyObject *list = NULL;
    PyObject *row = NULL;
    YapiResult ret;
    uint32_t rowCount, rows;

    if (anpCursorCheck(cursor) != YAPI_SUCCESS) {
        return NULL;
    }

    list = PyList_New(0);
    if (list == NULL) {
        return NULL;
    }

    for(rowCount = 0; fetchRows == 0 || rowCount < fetchRows; rowCount++) {
        rows = 0;
        Py_BEGIN_ALLOW_THREADS
        ret = yapiFetch(cursor->hStmt, &rows);
        Py_END_ALLOW_THREADS

        if (ret != YAPI_SUCCESS) {
            Py_DECREF(list);
            return anpRaiseAndReturnNullException();
        }

        if (rows <= 0) {
            break;
        }

        row = anpCursorCreateRow(cursor, 0);
        if ( row == NULL) {
            Py_DECREF(list);
            return NULL;
        }

        if (PyList_Append(list, row) < 0) {
            Py_DECREF(row);
            Py_DECREF(list);
            return NULL;
        }

        Py_DECREF(row);
    }

    return list;
}

static PyObject* anpCursorFetchMany(AnpCursor* cursor, PyObject* args, PyObject* keywordArgs)
{
    int32_t fetchRows = cursor->arraySize;
    static char*   keywordList[] = {"size", NULL};
    if (!PyArg_ParseTupleAndKeywords(args, keywordArgs, "|i", keywordList, &fetchRows)) {
        return NULL;
    }

    if (fetchRows <= 0) {
        return anpRaiseExceptionFromString(anpInterfaceErrorException,
               "The fetch size should be a number and greater than zero.");
    }

    return anpCursorFetch(cursor,fetchRows);
}

static PyObject* anpCursorFetchAll(AnpCursor* cursor, PyObject* args)
{
    return anpCursorFetch(cursor, 0);
}

static PyObject* anpCursorNextSet(AnpCursor* cursor, PyObject* args)
{
    return anpRaiseExceptionFromString(anpNotSupportedException, "nextset() not support");
}

static PyObject* anpCursorSetInputSizes(AnpCursor* cursor, PyObject* args)
{
    return anpRaiseExceptionFromString(anpNotSupportedException, "setinputsizes() not implement");
}

static PyObject* anpCursorSetOutputSize(AnpCursor* cursor, PyObject* args)
{
    return anpRaiseExceptionFromString(anpNotSupportedException, "setoutputsize() not implement");
}

static PyObject* anpCursorIter(AnpCursor* cursor)
{
    if (anpCursorCheck(cursor) != YAPI_SUCCESS) {
        return NULL;
    }

    Py_INCREF(cursor);
    return (PyObject*)cursor;
}

static PyObject* anpCursorNext(AnpCursor * cursor)
{
    YapiResult ret;
    if (anpCursorCheck(cursor) != YAPI_SUCCESS) {
        return NULL;
    }

    uint32_t rows;
    Py_BEGIN_ALLOW_THREADS
    ret = yapiFetch(cursor->hStmt, &rows);
    Py_END_ALLOW_THREADS
    if (ret != YAPI_SUCCESS) {
        return anpRaiseAndReturnNullException();
    }
    
    if (rows > 0) {
        return anpCursorCreateRow(cursor, 0);
    }

    return NULL;
}

static void anpCursorFree(AnpCursor* cursor)
{
    Py_CLEAR(cursor->numberBindVariables);
    Py_CLEAR(cursor->fetchVariables);
    Py_CLEAR(cursor->bindVariables);
    if (cursor->connection != NULL) {
        anpConnectionUnregisterCursor(cursor->connection, cursor);
    }
    if (cursor->hStmt != NULL) {
        yapiReleaseStmt(cursor->hStmt);
        cursor->hStmt = NULL;
    }

    Py_CLEAR(cursor->connection);
    Py_TYPE(cursor)->tp_free((PyObject*)cursor);
}

static PyObject *yaspyCursor_contextManagerEnter(AnpCursor *cursor,
        PyObject* args)
{
    Py_INCREF(cursor);
    return (PyObject*) cursor;
}

static PyObject *yaspyCursor_contextManagerExit(AnpCursor *cursor,
        PyObject* args)
{
    PyObject *excType, *excValue, *excTraceback, *result;
    if (!PyArg_ParseTuple(args, "OOO", &excType, &excValue, &excTraceback)) {
        return NULL;
    }

    result = anpCursorClose(cursor, NULL);
    if (result == NULL) {
        return NULL;
    }

    Py_DECREF(result);
    Py_INCREF(Py_False);
    return Py_False;
}

static PyMethodDef anpMethods[] = {
        {"callproc",     (PyCFunction) anpCursorCallProc,    METH_VARARGS  },
        {"close",        (PyCFunction) anpCursorClose,       METH_NOARGS},
        {"execute",      (PyCFunction) anpCursorExecute,     METH_VARARGS | METH_KEYWORDS},
        {"executemany",  (PyCFunction) anpCursorExecuteMany, METH_VARARGS | METH_KEYWORDS },
        {"fetchone",     (PyCFunction) anpCursorFetchOne,    METH_NOARGS},
        {"fetchmany",    (PyCFunction) anpCursorFetchMany,   METH_VARARGS | METH_KEYWORDS },
        {"fetchall",     (PyCFunction) anpCursorFetchAll,    METH_NOARGS },
        {"nextset",      (PyCFunction) anpCursorNextSet,     METH_NOARGS},
        {"setinputsizes", (PyCFunction) anpCursorSetInputSizes, METH_VARARGS },
        {"setoutputsize", (PyCFunction) anpCursorSetOutputSize, METH_VARARGS },
        {"var",          (PyCFunction)yaspyCursorVar, METH_VARARGS | METH_KEYWORDS},
        { "__enter__",   (PyCFunction) yaspyCursor_contextManagerEnter, METH_NOARGS },
        { "__exit__",    (PyCFunction) yaspyCursor_contextManagerExit, METH_VARARGS },
        {NULL, NULL}
};

static PyMemberDef anpMembers[] = {
        {"arraysize", T_UINT,      offsetof(AnpCursor, arraySize), 0},
        {"rowcount",  T_LONGLONG, offsetof(AnpCursor, rowCount), READONLY},
        {NULL}
};

static PyGetSetDef anpCalcMembers[] = {
        {"description", (getter) anpCursorGetDescription, 0, 0, 0},
        {NULL}
};

PyTypeObject anchorPyTypeCursor = {
        PyVarObject_HEAD_INIT(NULL, 0)
        .tp_name = "yaspy.Cursor",
        .tp_basicsize = sizeof(AnpCursor),
        .tp_dealloc = (destructor) anpCursorFree,
        .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE,
        .tp_iter = (getiterfunc)anpCursorIter,
        .tp_iternext = (iternextfunc)anpCursorNext,
        .tp_methods = anpMethods,
        .tp_members = anpMembers,
        .tp_getset = anpCalcMembers,
        .tp_init = (initproc) anpCursorInit,
        .tp_new = anpCursorNew
};

YapiResult anpRegistCursor(PyObject *module)
{
    PyType_Ready(&anchorPyTypeCursor);

    Py_INCREF(&anchorPyTypeCursor);
    if (PyModule_AddObject(module, "Cursor", (PyObject *) &anchorPyTypeCursor) < 0) {
        return YAPI_ERROR;
    }
    return YAPI_SUCCESS;
}
