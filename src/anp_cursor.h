#ifndef ANCHOR_ANP_CURSOR_H
#define ANCHOR_ANP_CURSOR_H

#include "Python.h"
#include "anp_cli.h"
#include "anp_connection.h"

typedef struct StAnpCursor {
    PyObject_HEAD
    YapiStmt* hStmt;
    AnpConnection *connection;
    /* Next open cursor on connection->openCursors (intrusive list). */
    struct StAnpCursor *nextCursor;
    // list of AnpVar's as bind parameters
    PyObject *bindVariables;
    /* NUMBER copies of explicitly supplied native numeric input Vars. */
    PyObject *numberBindVariables;
    uint32_t batchSize;
    PyObject* fetchVariables;
    PyObject* statment;

    uint32_t sqlType;
    uint32_t arraySize;
    uint32_t setInputSizes;
    uint32_t fetchArraySize;
    uint64_t rowCount;
    uint16_t sqlParamCnt;

    bool isOpen;
    bool isFail;
    /* GIL-001: set while an execute/executemany is in flight; concurrent use
     * of the same cursor raises InterfaceError instead of corrupting hStmt. */
    int busy;
} AnpCursor;

YapiResult anpRegistCursor(PyObject* module);
extern PyTypeObject anchorPyTypeCursor;
#endif //ANCHOR_ANP_CURSOR_H
