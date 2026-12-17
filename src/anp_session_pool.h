#ifndef ANCHOR_ANP_SESSION_POOL_H
#define ANCHOR_ANP_SESSION_POOL_H
#include "anp_module.h"

typedef struct AnpSessionPool AnpSessionPool;

struct AnpSessionPool {
    PyObject_HEAD
    YapiConnectPool *hConnPool;
    uint32_t  minSessions;
    uint32_t  maxSessions;
    uint32_t  sessionIncrement;
    uint32_t  mode;
    bool closeWithRollback;
    bool useNativeType;
    PyObject* username;
    PyObject* dsn;
    PyObject* password;
    AnpNumberAs numberAs;
    /* CP-002/CP-011: list of outstanding (acquired, not yet released) connections;
     * invalidated (hConn=NULL) when the pool is closed or freed. */
    PyObject* conns;
    /* INFRA-001: weakref support (gc cycles + weakref probe). */
    PyObject* weakreflist;
};

extern PyTypeObject anchorPyTypeSessionPool;

YapiResult anpRegistSessionPool(PyObject* module);
void anpSessionPoolUntrackConnection(PyObject* connObj);

#endif // ANCHOR_ANP_SESSION_POOL_H
