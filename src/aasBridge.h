#ifndef AAS_BRIDGE_H_
#define AAS_BRIDGE_H_

//
// FILE            aasBridge.h
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// The AAS server's shells and submodels as AssetChannels, written back, and its Operations executed.
//
// An AssetChannel's endpoint is a shell's id (or a submodel's). A thread of the plugin's own reads its model
// (aasModel.h) when the channel is added and again every pollInterval: the first read is handed over as the
// model; a read whose structure differs (an element added, a submodel removed) is the model again; else
// the leaves whose values changed, as { "values": [ ... ] } - their sourceTime the time of the read. A
// server that cannot be reached, or has no such shell, makes the channel dormant, with why.
//
// Write-back ("channelDirection": "both"): publish() is given a leaf's id and the client's value. A value
// that does not fit the element (its valueType) is refused at once; one that fits is queued, and a writer
// thread PATCHes it to .../submodel-elements/<idShortPath>/$value. A write the server refuses is logged,
// and the leaf is read back at once: the entity shows what the server has, not what was asked of it.
//
// Operations (Service Execution, the bridge an executor): a Service Registration's endpoint
// aas+http[s]://<host>[:<port>][<base path>]/submodels/<submodel id, base64url>/submodel-elements/<idShortPath>
// is an Operation; an invoker thread reads its variables, makes the execution input its input arguments by
// idShort (each one converted by its valueType), POSTs .../invoke and reports the output arguments by idShort.
//
#include <stdbool.h>                                  // bool
#include <stdint.h>                                   // int64_t

#include "corBridge/BridgeBroker.h"                   // BridgeBroker
#include "corBridge/BridgeDriver.h"                   // BridgeDirection

#include "aasHttp.h"                                  // AasTarget, AasTargets, AasTls



// -----------------------------------------------------------------------------
//
// AasConn - one Bridge's: its server, its threads, its AssetChannels (aasBridgeOpen). The plugin's own Bridge (the
// --bridgeConfig file's) has one, and so has each Bridge made over the broker's API (bridge ABI 17)
//
typedef struct AasConn AasConn;



// -----------------------------------------------------------------------------
//
// aasBridgeOpen - a Bridge's connection, its threads started: the poller's, the writer's and the invoker's. name:
// the Bridge's alias, the bridgeName of what it tells the broker; tag: its log lines' prefix. target is copied
// (its TLS context taken over); targetsP (its targets, aasTargetOf) and registryP (NULL: none - where a shell is
// looked up) are not owned; authorization and the TLS settings are kept for an Operation's own target (its
// credentials only on target's server). NULL: the threads could not be started (target then released)
//
extern AasConn* aasBridgeOpen(const char* name, const char* tag, AasTarget* targetP, AasTargets* targetsP, AasTarget* registryP, const char* authorization, const AasTls* tlsP, const BridgeBroker* brokerP);



// -----------------------------------------------------------------------------
//
// aasSubmodelChanged - an event about submodel id (aasPush): each AssetChannel of cnP with a leaf of it read at
// once; how many
//
extern int aasSubmodelChanged(AasConn* cnP, const char* id);



// -----------------------------------------------------------------------------
//
// aasBridgeClose - the threads stopped and joined (after the read, the write and the invocation in hand), cnP gone:
// none calls the broker after it returns (NULL: nothing). The writes still queued are dropped; each invocation still
// queued ends failed, why its reason - why NULL (the plugin's close): dropped too
//
extern void aasBridgeClose(AasConn* cnP, const char* why);



// -----------------------------------------------------------------------------
//
// aasEndpointAdd / Del - an AssetChannel's endpoint: a shell's or a submodel's id, read every pollMs
//
extern int aasEndpointAdd(AasConn* cnP, const char* root, BridgeDirection direction, int64_t pollMs);
extern int aasEndpointDel(AasConn* cnP, const char* root);



// -----------------------------------------------------------------------------
//
// aasPublish - a client's write to a leaf (its id), queued; BRIDGE_OK, BRIDGE_BAD_INPUT (the value does not
// fit the element), BRIDGE_UNSUPPORTED (an element that is not written back), BRIDGE_NOT_FOUND (no leaf of a
// write-back channel's model has the id), BRIDGE_ERR (the server has never answered, the queue is full)
//
extern int aasPublish(AasConn* cnP, const char* nodeId, const char* json);



// -----------------------------------------------------------------------------
//
// aasPayloadCheck - BridgeDriver.payloadCheck: does a client's value fit the leaf's valueType?
//
extern int aasPayloadCheck(AasConn* cnP, const char* endpoint, const char* attribute, const char* json, char* reasonBuf, int reasonBufLen);



// -----------------------------------------------------------------------------
//
// aasServes - is httpUrl ("http[s]://<host>[:<port>]/...") on cnP's server: the same scheme, host and port, and
// under its base path? The base path's length (the longest one is the Bridge's that serves it); -1: no
//
extern int aasServes(AasConn* cnP, const char* httpUrl);



// -----------------------------------------------------------------------------
//
// aasSameServer - the same server.url (scheme, host, port and base path)?
//
extern bool aasSameServer(AasConn* aP, AasConn* bP);



// -----------------------------------------------------------------------------
//
// aasServiceExecute - BridgeDriver.serviceExecute: an Operation invoked by cnP's invoker, queued; the outcome
// reported by serviceUpdateIn
//
extern int aasServiceExecute(AasConn* cnP, const char* url, const char* executionId, const char* inputJson);



// -----------------------------------------------------------------------------
//
// aasInventory - BridgeDriver.inventory: from NULL, the server's shells and submodels; from an id, that
// shell's (or submodel's) model as the node tree
//
extern int aasInventory(AasConn* cnP, const char* from, int depth, int timeoutMs, char** jsonP, char* errBuf, int errBufLen);

#endif  // AAS_BRIDGE_H_
