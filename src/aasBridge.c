//
// FILE            aasBridge.c
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//
// The AAS server's shells and submodels as AssetChannels, written back, and its Operations - see header.
//
#include <pthread.h>                                  // pthread_*
#include <signal.h>                                   // sigset_t, SIGPIPE
#include <stdbool.h>                                  // bool
#include <stdint.h>                                   // int64_t
#include <stdio.h>                                    // snprintf
#include <stdlib.h>                                   // malloc, calloc, free
#include <string.h>                                   // strcmp, strdup, strlen, strncmp, strcspn
#include <strings.h>                                  // strcasecmp, strncasecmp
#include <time.h>                                     // clock_gettime, gmtime_r
#include <unistd.h>                                   // usleep

#include "corLog/corLog.h"                            // COR_E, COR_W, COR_I, COR_V
#include "corAlloc/CorAlloc.h"                        // CorAlloc
#include "corAlloc/corAllocBufferInit.h"              // corAllocBufferInit
#include "corAlloc/corAllocBufferReset.h"             // corAllocBufferReset
#include "corAlloc/corAllocStrdup.h"                  // corAllocStrdup
#include "corTree/CorNode.h"                          // CorNode
#include "corTree/corTreeBuilder.h"                   // corTreeObject, corTreeArray, corTreeString, corTreeChildAdd
#include "corTree/corTreeChildReplace.h"              // corTreeChildReplace
#include "corTree/corTreeClone.h"                     // corTreeClone
#include "corTree/corTreeLookup.h"                    // corTreeLookup

#include "corBridge/BridgeBroker.h"                   // BridgeBroker, BRIDGE_*
#include "corBridge/BridgeDriver.h"                   // BridgeDirection

#include "aasHttp.h"                                  // AasTarget, aasRequest, aasHttpError
#include "aasModel.h"                                 // aasModelRead, AasRead, AasLeaf, aasValue*
#include "aasBridge.h"                                // Own interface



//
// QUEUE_MAX    - the writes (and the invocations) waiting
// TIMEOUT_MS   - a request's: a read, a write, an invocation's answer
// INVOKE_TIME  - how long the server may take over an Operation (its clientTimeoutDuration)
//
#define QUEUE_MAX     256
#define TIMEOUT_MS    10000
#define INVOKE_TIME   "PT60S"
#define INVOKE_MS     65000



//
// READING - Endpoint.nextPoll during a read: whoever wants another one after it (an event, a write refused) sets it
//           to 0, and the read's end leaves that as it is
//
#define READING       INT64_MAX



// -----------------------------------------------------------------------------
//
// Endpoint - an AssetChannel's model root, and what its last read found
//
typedef struct Endpoint
{
  char*            root;
  BridgeDirection  direction;
  int64_t          pollMs;
  int64_t          nextPoll;                          // monotonic ms; 0: at once; READING: a read is on its way
  char*            skeleton;                          // the last model handed over; NULL: none yet
  AasLeaf*         leafV;                             // its leaves, their last values
  int              leaves;
  unsigned int     generation;                        // a write queued or done: a read across it compares no values
  int              lastStatus;                        // -1: never read
  char             lastWhy[512];
  bool             available;
} Endpoint;



// -----------------------------------------------------------------------------
//
// Job - a write of a leaf (the writer's), or an Operation invoked (the invoker's)
//
typedef struct Job
{
  char*         leafId;                               // a write's
  char*         path;
  char*         body;
  char*         bodyText;                             // the body, numbers and booleans as strings (NULL: none)
  char*         echo;                                 // the value as the next read renders it
  uint64_t      sequence;                             // AasConn.sequence when it was queued
  bool          list;                                 // a list: path the element's, written by a PUT of the element
  AasTarget*    serverP;                              // a write's: the server of the leaf's submodel (not owned)
  AasTarget     target;                               // an invocation's - its own TLS context
  char*         executionId;
  char*         input;
  struct Job*   next;
} Job;



// -----------------------------------------------------------------------------
//
// Queue -
//
typedef struct Queue
{
  Job*            head;
  Job*            tail;
  int             count;
  pthread_cond_t  cond;
} Queue;



// -----------------------------------------------------------------------------
//
// AasConn - a Bridge's: its server, its threads, its AssetChannels and the queues of its writes and invocations
//
struct AasConn
{
  char*                name;                          // the Bridge's alias - the upcalls' bridgeName ("aas": the file's)
  char*                tag;                           // the log lines' "aas", "aas '<alias>'" for a Bridge made over the API
  AasTarget            target;
  AasTargets*          targetsP;                      // its targets (aasTargetOf) - not owned
  char*                authorization;                 // for an Operation on target's server
  AasTarget*           registryP;                     // where a shell is looked up; NULL: no registry
  AasTls               tls;                           // for an Operation's target - its strings strdup'd
  const BridgeBroker*  brokerP;
  volatile bool        stop;
  bool                 valuesAsText;                  // the server takes ValueOnly numbers and booleans as strings only (writer thread)
  bool                 threads;
  pthread_t            pollThread;
  pthread_t            writerThread;
  pthread_t            invokerThread;

  pthread_mutex_t      mutex;
  Endpoint**           endpointV;
  int                  endpoints;
  Queue                writes;
  Queue                invocations;
  uint64_t             sequence;                      // of the writes queued and the samples made: which was first
};



// -----------------------------------------------------------------------------
//
// nowMs - monotonic
//
static int64_t nowMs(void)
{
  struct timespec ts;

  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}



// -----------------------------------------------------------------------------
//
// nowIso - the wall clock as ISO 8601, UTC, milliseconds: a value's sourceTime
//
static void nowIso(char* buf, int size, int64_t* nsP)
{
  struct timespec ts;
  struct tm       tm;

  clock_gettime(CLOCK_REALTIME, &ts);
  gmtime_r(&ts.tv_sec, &tm);
  snprintf(buf, size, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
           tm.tm_hour, tm.tm_min, tm.tm_sec, (int) (ts.tv_nsec / 1000000));
  *nsP = (int64_t) ts.tv_sec * 1000000000 + ts.tv_nsec;
}



// -----------------------------------------------------------------------------
//
// sigpipeBlock - a write to a server that has closed the connection fails; it must not kill the broker
//
static void sigpipeBlock(void)
{
  sigset_t set;

  sigemptyset(&set);
  sigaddset(&set, SIGPIPE);
  pthread_sigmask(SIG_BLOCK, &set, NULL);
}



// -----------------------------------------------------------------------------
//
// statusIn - whether a channel carries, and why not (ABI 12)
//
static void statusIn(AasConn* cnP, const char* root, bool available, const char* why)
{
#if BRIDGE_ABI_VERSION >= 12
  if ((cnP->brokerP != NULL) && (cnP->brokerP->abiVersion >= 12) && (cnP->brokerP->channelStatusIn != NULL))
    cnP->brokerP->channelStatusIn(cnP->name, root, (available == true) ? BridgeChannelAvailable : BridgeChannelDormant, why);
#else
  (void) root;
  (void) available;
  (void) why;
#endif
}



// -----------------------------------------------------------------------------
//
// endpointFind - under the mutex
//
static Endpoint* endpointFind(AasConn* cnP, const char* root)
{
  for (int ix = 0; ix < cnP->endpoints; ix++)
  {
    if (strcmp(cnP->endpointV[ix]->root, root) == 0)
      return cnP->endpointV[ix];
  }

  return NULL;
}



// -----------------------------------------------------------------------------
//
// leafFind - the leaf of that id in the last model of an endpoint; under the mutex
//
static AasLeaf* leafFind(AasConn* cnP, const char* id, Endpoint** epPP)
{
  for (int ix = 0; ix < cnP->endpoints; ix++)
  {
    Endpoint* epP = cnP->endpointV[ix];

    for (int lx = 0; lx < epP->leaves; lx++)
    {
      if (strcmp(epP->leafV[lx].id, id) == 0)
      {
        if (epPP != NULL)
          *epPP = epP;
        return &epP->leafV[lx];
      }
    }
  }

  return NULL;
}



// -----------------------------------------------------------------------------
//
// leavesFree -
//
static void leavesFree(AasLeaf* leafV, int leaves)
{
  for (int ix = 0; ix < leaves; ix++)
    aasLeafFree(&leafV[ix]);
  free(leafV);
}



// -----------------------------------------------------------------------------
//
// endpointFree -
//
static void endpointFree(Endpoint* epP)
{
  free(epP->root);
  free(epP->skeleton);
  leavesFree(epP->leafV, epP->leaves);
  free(epP);
}



// -----------------------------------------------------------------------------
//
// endpointForget - what was handed over last did not get there: the next read hands the model over, whole. Under
// the mutex
//
static void endpointForget(Endpoint* epP)
{
  free(epP->skeleton);
  epP->skeleton = NULL;
}



// -----------------------------------------------------------------------------
//
// pollOne - one read of an endpoint's model: handed over as the model, or as the values that changed
//
static void pollOne(AasConn* cnP, const char* root, unsigned int generation)
{
  CorAlloc ka;
  char     kaBuf[32 * 1024];
  AasRead  read;
  char     why[512];

  corAllocBufferInit(&ka, kaBuf, sizeof(kaBuf), 256 * 1024, NULL, "aas read");

  int status = aasModelRead(&cnP->target, cnP->registryP, cnP->targetsP, &ka, root, &read, why, sizeof(why));

  pthread_mutex_lock(&cnP->mutex);

  Endpoint* epP = endpointFind(cnP, root);

  if (epP == NULL)                                    // deleted while it was read
  {
    pthread_mutex_unlock(&cnP->mutex);
    aasReadRelease(&read);
    corAllocBufferReset(&ka, false);
    return;
  }

  if (epP->nextPoll == READING)
    epP->nextPoll = nowMs() + epP->pollMs;

  if (status != 200)
  {
    bool    news   = (epP->lastStatus != status) || (strcmp(epP->lastWhy, why) != 0);
    int64_t pollMs = epP->pollMs;

    epP->lastStatus = status;
    epP->available  = false;
    snprintf(epP->lastWhy, sizeof(epP->lastWhy), "%s", why);
    pthread_mutex_unlock(&cnP->mutex);

    if (news == true)
    {
      COR_W("%s: '%s': %s - read again every %lld ms", cnP->tag, root, why, (long long) pollMs);
      statusIn(cnP, root, false, why);
    }

    corAllocBufferReset(&ka, false);
    return;
  }

  bool    wasAvailable = epP->available;
  char*   sample       = NULL;
  char    time[64];
  int64_t timeNs;

  epP->available  = true;
  epP->lastStatus = 200;
  epP->lastWhy[0] = 0;

  nowIso(time, sizeof(time), &timeNs);

  if ((epP->skeleton == NULL) || (strcmp(epP->skeleton, read.skeleton) != 0))
  {
    //
    // The first read, or the structure changed: the model, whole - and its leaves are the ones kept
    //
    sample = aasRender(read.sampleP);

    if (sample == NULL)
    {
      free(read.skeleton);
      read.skeleton = NULL;                           // no memory for it: the next read hands it over
    }

    free(epP->skeleton);
    leavesFree(epP->leafV, epP->leaves);

    epP->skeleton = read.skeleton;
    epP->leafV    = read.leafV;
    epP->leaves   = read.leaves;
    read.skeleton = NULL;
    read.leafV    = NULL;
    read.leaves   = 0;

    cnP->sequence++;
    for (int ix = 0; ix < epP->leaves; ix++)
    {
      epP->leafV[ix].valueP     = NULL;
      epP->leafV[ix].handedOver = cnP->sequence;
    }

    COR_V("%s: '%s': the model (%d leaves)", cnP->tag, root, epP->leaves);
  }
  else if (epP->generation == generation)
  {
    //
    // The same structure - the same leaves, in the same order: those whose value changed
    //
    CorNode* sampleP = corTreeObject(&ka, NULL);
    CorNode* valuesP = corTreeArray(&ka, "values");
    char*    timeKa  = corAllocStrdup(&ka, time);

    corTreeChildAdd(sampleP, valuesP);
    cnP->sequence++;

    for (int ix = 0; ix < epP->leaves; ix++)
    {
      AasLeaf* oldP = &epP->leafV[ix];
      AasLeaf* newP = &read.leafV[ix];

      //
      // What the structure does not show: the registry may have moved the submodel, the element have got another
      // valueType, a Property have become a Range
      //
      char* oldType = oldP->valueType;

      oldP->serverP   = newP->serverP;
      oldP->kind      = newP->kind;
      oldP->valueType = newP->valueType;
      newP->valueType = oldType;

      if ((oldP->valueJson != NULL) && (strcmp(oldP->valueJson, newP->valueJson) == 0))
        continue;

      CorNode* itemP = corTreeObject(&ka, NULL);

      corTreeChildAdd(itemP, corTreeString(&ka, "id", newP->id));
      corTreeChildAdd(itemP, corTreeClone(&ka, newP->valueP));
      corTreeChildAdd(itemP, corTreeString(&ka, "sourceTime", timeKa));
      corTreeChildAdd(valuesP, itemP);

      free(oldP->valueJson);
      oldP->valueJson  = newP->valueJson;
      oldP->handedOver = cnP->sequence;
      newP->valueJson  = NULL;
    }

    if ((valuesP->value.head != NULL) && ((sample = aasRender(sampleP)) == NULL))
      endpointForget(epP);
  }

  pthread_mutex_unlock(&cnP->mutex);

  if (wasAvailable == false)
  {
    COR_I("%s: '%s' read from %s:%d", cnP->tag, root, cnP->target.host, cnP->target.port);
    statusIn(cnP, root, true, NULL);
  }

  if ((sample != NULL) && (cnP->brokerP != NULL))
  {
    int r = cnP->brokerP->sampleIn(cnP->name, root, sample, timeNs);

    COR_V("%s: sample on '%s' (%d): %.300s", cnP->tag, root, r, sample);
    if ((r != BRIDGE_OK) && (r != BRIDGE_NOT_FOUND))
      COR_W("%s: the sample on '%s' was not taken (%d)", cnP->tag, root, r);

    //
    // Handed over again by the next read, whole: what the broker did not store (BRIDGE_BAD_INPUT: it would be refused
    // again), and what a client's write crossed - the sample may have put the value from before it in its place, and
    // the write's echo is no change
    //
    pthread_mutex_lock(&cnP->mutex);
    if (((epP = endpointFind(cnP, root)) != NULL) && ((r == BRIDGE_ERR) || (epP->generation != generation)))
      endpointForget(epP);
    if ((epP != NULL) && (epP->generation != generation))
      epP->nextPoll = 0;
    pthread_mutex_unlock(&cnP->mutex);
  }

  free(sample);
  aasReadRelease(&read);
  corAllocBufferReset(&ka, false);
}



// -----------------------------------------------------------------------------
//
// pollMain - each endpoint read when it is due
//
static void* pollMain(void* arg)
{
  AasConn* cnP = (AasConn*) arg;
  sigpipeBlock();

  while (cnP->stop == false)
  {
    char*        root       = NULL;
    unsigned int generation = 0;
    int64_t      now        = nowMs();

    pthread_mutex_lock(&cnP->mutex);

    Endpoint* dueP = NULL;

    for (int ix = 0; ix < cnP->endpoints; ix++)
    {
      if ((cnP->endpointV[ix]->nextPoll <= now) && ((dueP == NULL) || (cnP->endpointV[ix]->nextPoll < dueP->nextPoll)))
        dueP = cnP->endpointV[ix];
    }

    if ((dueP != NULL) && ((root = strdup(dueP->root)) != NULL))
    {
      generation     = dueP->generation;
      dueP->nextPoll = READING;
    }

    pthread_mutex_unlock(&cnP->mutex);

    if (root == NULL)
    {
      usleep(50 * 1000);
      continue;
    }

    pollOne(cnP, root, generation);
    free(root);
  }

  return NULL;
}



// -----------------------------------------------------------------------------
//
// jobFree -
//
static void jobFree(Job* jP)
{
  free(jP->leafId);
  free(jP->path);
  free(jP->body);
  free(jP->bodyText);
  free(jP->echo);
  free(jP->executionId);
  free(jP->input);
  aasTargetRelease(&jP->target);
  free(jP);
}



// -----------------------------------------------------------------------------
//
// jobAdd - to a queue; false: it is full. Under the mutex
//
static bool jobAdd(AasConn* cnP, Queue* qP, Job* jP)
{
  if (qP->count >= QUEUE_MAX)
    return false;

  if (qP->tail == NULL)
    qP->head = jP;
  else
    qP->tail->next = jP;

  qP->tail = jP;
  qP->count++;

  pthread_cond_signal(&qP->cond);
  return true;
}



// -----------------------------------------------------------------------------
//
// jobNext - the next job of a queue, waiting for one; NULL: stopped
//
static Job* jobNext(AasConn* cnP, Queue* qP)
{
  pthread_mutex_lock(&cnP->mutex);

  while ((qP->head == NULL) && (cnP->stop == false))
    pthread_cond_wait(&qP->cond, &cnP->mutex);

  Job* jP = NULL;

  if (cnP->stop == false)
  {
    jP       = qP->head;
    qP->head = jP->next;
    if (qP->head == NULL)
      qP->tail = NULL;
    qP->count--;
  }

  pthread_mutex_unlock(&cnP->mutex);
  return jP;
}



// -----------------------------------------------------------------------------
//
// listWrite - a list's new values: the element read (GET), its items replaced, written whole (PUT); the status,
// the server's answer (or why not) malloc'd in *answerP
//
static int listWrite(Job* jP, char** answerP)
{
  CorAlloc ka;
  char     kaBuf[16 * 1024];
  char*    got    = NULL;
  int      status = aasRequest(jP->serverP, "GET", jP->path, NULL, &got, TIMEOUT_MS);

  if (status != 200)
  {
    *answerP = got;
    return status;
  }

  corAllocBufferInit(&ka, kaBuf, sizeof(kaBuf), 64 * 1024, NULL, "aas list write");

  CorNode*    elementP = (got != NULL) ? aasParse(&ka, got) : NULL;
  CorNode*    itemsP   = ((elementP != NULL) && (elementP->type == CorObject)) ? corTreeLookup(elementP, "value") : NULL;
  CorNode*    valuesP  = aasParse(&ka, (jP->bodyText != NULL) ? jP->bodyText : jP->body);   // every value a string
  CorNode*    typeP    = ((elementP != NULL) && (elementP->type == CorObject)) ? corTreeLookup(elementP, "modelType") : NULL;
  const char* type     = ((typeP != NULL) && (typeP->type == CorString)) ? typeP->value.s : NULL;

  free(got);

  if ((type == NULL) || (strcmp(type, "SubmodelElementList") != 0) || ((itemsP != NULL) && (itemsP->type != CorArray)) || (valuesP == NULL) || (valuesP->type != CorArray))
  {
    *answerP = strdup("the element read is no SubmodelElementList");
    corAllocBufferReset(&ka, false);
    return 502;
  }

  //
  // Each item the first one's copy (its modelType, valueType, semanticId), its value the new one; no item yet:
  // a Property of the list's valueTypeListElement
  //
  CorNode* templateP = ((itemsP != NULL) && (itemsP->value.head != NULL)) ? itemsP->value.head : NULL;

  if ((templateP != NULL) && (templateP->type != CorObject))
  {
    *answerP = strdup("the list's first item is no element");
    corAllocBufferReset(&ka, false);
    return 502;
  }

  if (templateP == NULL)
  {
    CorNode* vtP = corTreeLookup(elementP, "valueTypeListElement");

    templateP = corTreeObject(&ka, NULL);
    corTreeChildAdd(templateP, corTreeString(&ka, "modelType", "Property"));
    corTreeChildAdd(templateP, corTreeString(&ka, "valueType", ((vtP != NULL) && (vtP->type == CorString)) ? vtP->value.s : "xs:string"));
  }

  CorNode* newP = corTreeArray(&ka, "value");

  for (CorNode* vP = valuesP->value.head; vP != NULL; vP = vP->next)
  {
    CorNode* itemP  = corTreeClone(&ka, templateP);
    CorNode* oldP   = (itemP != NULL) ? corTreeLookup(itemP, "value") : NULL;
    char*    text   = (vP->type == CorString) ? vP->value.s : aasRender(vP);
    CorNode* textP  = (text != NULL) ? corTreeString(&ka, "value", corAllocStrdup(&ka, text)) : NULL;

    if ((text != NULL) && (vP->type != CorString))
      free(text);

    if ((itemP == NULL) || (textP == NULL))
    {
      corAllocBufferReset(&ka, false);
      *answerP = strdup("out of memory");
      return 500;
    }

    if (oldP != NULL)
      corTreeChildReplace(itemP, oldP, textP);
    else
      corTreeChildAdd(itemP, textP);

    corTreeChildAdd(newP, itemP);
  }

  if (itemsP != NULL)
    corTreeChildReplace(elementP, itemsP, newP);
  else
    corTreeChildAdd(elementP, newP);

  char* body = aasRender(elementP);

  corAllocBufferReset(&ka, false);

  if (body == NULL)
  {
    *answerP = strdup("out of memory");
    return 500;
  }

  status = aasRequest(jP->serverP, "PUT", jP->path, body, answerP, TIMEOUT_MS);
  free(body);

  return status;
}



// -----------------------------------------------------------------------------
//
// leafWrite - a write to the server: PATCH of the element's $value (the ValueOnly form); a list a PUT of the
// element - read, its items replaced (neither BaSyx, 501, nor FA³ST, 204 and the old items kept when their number
// changes, writes a list by its $value)
//
static void leafWrite(AasConn* cnP, Job* jP)
{
  char*       answer = NULL;
  const char* body   = ((cnP->valuesAsText == true) && (jP->bodyText != NULL)) ? jP->bodyText : jP->body;
  const char* verb   = (jP->list == true) ? "PUT" : "PATCH";
  int         status = (jP->list == true) ? listWrite(jP, &answer) : aasRequest(jP->serverP, "PATCH", jP->path, body, &answer, TIMEOUT_MS);
  bool        ok     = (status >= 200) && (status <= 299);

  if (jP->list == true)
    body = jP->body;

  //
  // Refused with a number or a boolean in it, by a server that is not refusing who we are or where we write: once
  // more with them as strings. Taken, every write to this server is sent so from now on
  //
  if ((jP->list == false) && (ok == false) && (status >= 400) && (status != 401) && (status != 403) && (status != 404) && (body != jP->bodyText) && (jP->bodyText != NULL))
  {
    char* answerText = NULL;
    int   statusText = aasRequest(jP->serverP, "PATCH", jP->path, jP->bodyText, &answerText, TIMEOUT_MS);

    if ((statusText >= 200) && (statusText <= 299))
    {
      COR_W("%s: PATCH %s %s: %d, %s: %d - the server takes numbers and booleans as strings only (IDTA-01001's ValueOnly has them "
            "as JSON numbers and booleans): sent as strings from now on", cnP->tag, jP->path, jP->body, status, jP->bodyText, statusText);
      cnP->valuesAsText = true;
      ok           = true;
      status       = statusText;
      body         = jP->bodyText;
    }

    if (answerText != NULL) free(answerText);
  }

  if (ok == true)
    COR_V("%s: %s %s %s: %d", cnP->tag, verb, jP->path, body, status);
  else if (status == 0)
    COR_W("%s: %s %s %s: %s - the element is read back", cnP->tag, verb, jP->path, body, aasHttpError());
  else
    COR_W("%s: %s %s %s: %d %.300s - the element is read back", cnP->tag, verb, jP->path, body, status, (answer != NULL) ? answer : "");

  free(answer);

  pthread_mutex_lock(&cnP->mutex);

  Endpoint* epP   = NULL;
  AasLeaf*  leafP = leafFind(cnP, jP->leafId, &epP);

  if (leafP != NULL)
  {
    free(leafP->valueJson);

    if ((ok == true) && (leafP->handedOver < jP->sequence))
    {
      leafP->valueJson = jP->echo;                    // the server has it, and the broker: its next read is no change
      jP->echo         = NULL;
    }
    else
    {
      leafP->valueJson = NULL;                        // refused, or the value from before it handed over since: the next read hands it over, whatever it is
      epP->nextPoll    = 0;
    }

    epP->generation++;
  }

  pthread_mutex_unlock(&cnP->mutex);
}



// -----------------------------------------------------------------------------
//
// writerMain - the writes, one at a time
//
static void* writerMain(void* arg)
{
  AasConn* cnP = (AasConn*) arg;
  sigpipeBlock();

  Job* jP;

  while ((jP = jobNext(cnP, &cnP->writes)) != NULL)
  {
    leafWrite(cnP, jP);
    jobFree(jP);
  }

  return NULL;
}



// -----------------------------------------------------------------------------
//
// serviceEnd - an invocation's outcome to the broker: output (JSON) or why it failed
//
static void serviceEnd(AasConn* cnP, const char* executionId, const char* output, const char* why)
{
#if BRIDGE_ABI_VERSION >= 11
  if ((cnP->brokerP == NULL) || (cnP->brokerP->abiVersion < 11) || (cnP->brokerP->serviceUpdateIn == NULL))
    return;

  int r;

  if (why == NULL)
    r = cnP->brokerP->serviceUpdateIn(cnP->name, executionId, "completed", NULL, output, NULL);
  else
  {
    CorAlloc ka;
    char     kaBuf[4096];

    corAllocBufferInit(&ka, kaBuf, sizeof(kaBuf), 4096, NULL, "aas problem");

    CorNode* pdP = corTreeObject(&ka, NULL);

    corTreeChildAdd(pdP, corTreeString(&ka, "type",   "https://uri.etsi.org/ngsi-ld/errors/InternalError"));
    corTreeChildAdd(pdP, corTreeString(&ka, "title",  "The AAS operation failed"));
    corTreeChildAdd(pdP, corTreeInteger(&ka, "status", 502));
    corTreeChildAdd(pdP, corTreeString(&ka, "detail", (char*) why));

    char* pd = aasRender(pdP);

    r = cnP->brokerP->serviceUpdateIn(cnP->name, executionId, "failed", NULL, NULL, pd);
    free(pd);
    corAllocBufferReset(&ka, false);
  }

  if ((r != BRIDGE_OK) && (r != BRIDGE_NOT_FOUND))
    COR_W("%s: the broker did not take the end of execution '%s' (%d)", cnP->tag, executionId, r);
#else
  (void) executionId;
  (void) output;
  (void) why;
#endif
}



// -----------------------------------------------------------------------------
//
// argumentsAdd - an Operation's variables (inputVariables or inoutputVariables) as its arguments, from the
// input by idShort - each one converted by its valueType. NULL: done; else why not
//
static const char* argumentsAdd(CorAlloc* kaP, CorNode* argsP, CorNode* varsP, CorNode* inputP, char* whyBuf, int whyLen)
{
  for (CorNode* varP = (varsP != NULL) ? varsP->value.head : NULL; varP != NULL; varP = varP->next)
  {
    CorNode*    valueP    = (varP->type == CorObject) ? corTreeLookup(varP, "value") : NULL;
    CorNode*    idShortP  = ((valueP != NULL) && (valueP->type == CorObject)) ? corTreeLookup(valueP, "idShort") : NULL;
    CorNode*    typeP     = (idShortP != NULL) ? corTreeLookup(valueP, "modelType") : NULL;
    CorNode*    vtP       = (idShortP != NULL) ? corTreeLookup(valueP, "valueType") : NULL;
    const char* valueType = ((vtP != NULL) && (vtP->type == CorString)) ? vtP->value.s : NULL;

    if ((idShortP == NULL) || (idShortP->type != CorString))
      continue;

    const char* idShort = idShortP->value.s;

    if ((typeP == NULL) || (typeP->type != CorString) || (strcmp(typeP->value.s, "Property") != 0))
    {
      snprintf(whyBuf, whyLen, "the operation's variable '%.100s' is no Property - only Properties are taken", idShort);
      return whyBuf;
    }

    CorNode* inP = corTreeLookup(inputP, idShort);

    if (inP == NULL)
    {
      snprintf(whyBuf, whyLen, "the input has no '%.100s' - an input variable of the operation", idShort);
      return whyBuf;
    }

    char why[256];

    if (aasValueCheck(AasLeafProperty, valueType, inP, why, sizeof(why)) != NULL)
    {
      snprintf(whyBuf, whyLen, "the input variable '%.100s': %s", idShort, why);
      return whyBuf;
    }

    char* text = aasValueText(inP);

    if (text == NULL)
    {
      snprintf(whyBuf, whyLen, "out of memory");
      return whyBuf;
    }

    CorNode* argP  = corTreeObject(kaP, NULL);
    CorNode* propP = corTreeObject(kaP, "value");

    corTreeChildAdd(propP, corTreeString(kaP, "modelType", "Property"));
    corTreeChildAdd(propP, corTreeString(kaP, "idShort",   (char*) idShort));
    if (valueType != NULL)
      corTreeChildAdd(propP, corTreeString(kaP, "valueType", (char*) valueType));
    corTreeChildAdd(propP, corTreeString(kaP, "value", corAllocStrdup(kaP, text)));
    corTreeChildAdd(argP, propP);
    corTreeChildAdd(argsP, argP);
    free(text);
  }

  return NULL;
}



// -----------------------------------------------------------------------------
//
// isVariable - an input member names one of the variables
//
static bool isVariable(CorNode* varsP, const char* name)
{
  for (CorNode* varP = (varsP != NULL) ? varsP->value.head : NULL; varP != NULL; varP = varP->next)
  {
    CorNode* valueP   = (varP->type == CorObject) ? corTreeLookup(varP, "value") : NULL;
    CorNode* idShortP = ((valueP != NULL) && (valueP->type == CorObject)) ? corTreeLookup(valueP, "idShort") : NULL;

    if ((idShortP != NULL) && (idShortP->type == CorString) && (strcmp(idShortP->value.s, name) == 0))
      return true;
  }

  return false;
}



// -----------------------------------------------------------------------------
//
// outputAdd - an OperationResult's arguments, by idShort, converted by their valueType
//
static void outputAdd(CorAlloc* kaP, CorNode* outputP, CorNode* argsP)
{
  for (CorNode* argP = ((argsP != NULL) && (argsP->type == CorArray)) ? argsP->value.head : NULL; argP != NULL; argP = argP->next)
  {
    CorNode* valueP   = (argP->type == CorObject) ? corTreeLookup(argP, "value") : NULL;
    CorNode* idShortP = ((valueP != NULL) && (valueP->type == CorObject)) ? corTreeLookup(valueP, "idShort") : NULL;
    CorNode* vP       = (idShortP != NULL) ? corTreeLookup(valueP, "value") : NULL;
    CorNode* vtP      = (idShortP != NULL) ? corTreeLookup(valueP, "valueType") : NULL;

    if ((idShortP == NULL) || (idShortP->type != CorString) || (corTreeLookup(outputP, idShortP->value.s) != NULL))
      continue;

    if ((vP != NULL) && (vP->type == CorString))
      corTreeChildAdd(outputP, aasTypedValue(kaP, idShortP->value.s, ((vtP != NULL) && (vtP->type == CorString)) ? vtP->value.s : NULL, vP->value.s));
    else if (vP != NULL)
    {
      CorNode* copyP = corTreeClone(kaP, vP);

      copyP->name = idShortP->value.s;
      corTreeChildAdd(outputP, copyP);
    }
  }
}



// -----------------------------------------------------------------------------
//
// invoke - an Operation: its variables read, the input made its arguments, POST .../invoke
//
static void invoke(AasConn* cnP, Job* jP)
{
  CorAlloc ka;
  char     kaBuf[16 * 1024];
  char     why[1024];
  char*    body   = NULL;
  char*    output = NULL;

  why[0] = 0;
  corAllocBufferInit(&ka, kaBuf, sizeof(kaBuf), 64 * 1024, NULL, "aas invoke");

  int      status = aasRequest(&jP->target, "GET", "", NULL, &body, TIMEOUT_MS);
  CorNode* opP    = ((status == 200) && (body != NULL)) ? aasParse(&ka, body) : NULL;
  CorNode* typeP  = ((opP != NULL) && (opP->type == CorObject)) ? corTreeLookup(opP, "modelType") : NULL;

  free(body);
  body = NULL;

  if (status == 0)
    snprintf(why, sizeof(why), "the operation could not be read: %s", aasHttpError());
  else if (status == 404)
    snprintf(why, sizeof(why), "the server has no such operation");
  else if (status != 200)
    snprintf(why, sizeof(why), "the operation could not be read: %d", status);
  else if ((typeP == NULL) || (typeP->type != CorString) || (strcmp(typeP->value.s, "Operation") != 0))
    snprintf(why, sizeof(why), "the element is no Operation");

  CorNode* inputP = (why[0] == 0) ? aasParse(&ka, jP->input) : NULL;

  if ((why[0] == 0) && ((inputP == NULL) || (inputP->type != CorObject)))
    snprintf(why, sizeof(why), "the input is no JSON object");

  CorNode* inVarsP    = (why[0] == 0) ? corTreeLookup(opP, "inputVariables")    : NULL;
  CorNode* inoutVarsP = (why[0] == 0) ? corTreeLookup(opP, "inoutputVariables") : NULL;

  if ((inVarsP != NULL) && (inVarsP->type != CorArray))         // a server's: not to be walked as if it were
    inVarsP = NULL;
  if ((inoutVarsP != NULL) && (inoutVarsP->type != CorArray))
    inoutVarsP = NULL;

  //
  // Each member of the input a variable - but the entity's own id and type, which the broker puts in it
  //
  for (CorNode* inP = (why[0] == 0) ? inputP->value.head : NULL; inP != NULL; inP = inP->next)
  {
    if ((strcmp(inP->name, "id") == 0) || (strcmp(inP->name, "type") == 0))
      continue;

    if ((isVariable(inVarsP, inP->name) == false) && (isVariable(inoutVarsP, inP->name) == false))
    {
      snprintf(why, sizeof(why), "'%.100s' is no input variable of the operation", inP->name);
      break;
    }
  }

  CorNode* requestP = corTreeObject(&ka, NULL);
  CorNode* inArgsP  = corTreeArray(&ka, "inputArguments");
  CorNode* ioArgsP  = corTreeArray(&ka, "inoutputArguments");

  corTreeChildAdd(requestP, inArgsP);
  corTreeChildAdd(requestP, ioArgsP);
  corTreeChildAdd(requestP, corTreeString(&ka, "clientTimeoutDuration", INVOKE_TIME));

  if (why[0] == 0)
    argumentsAdd(&ka, inArgsP, inVarsP, inputP, why, sizeof(why));
  if (why[0] == 0)
    argumentsAdd(&ka, ioArgsP, inoutVarsP, inputP, why, sizeof(why));

  if (why[0] == 0)
  {
    char* request = aasRender(requestP);

    status = aasRequest(&jP->target, "POST", "/invoke", request, &body, INVOKE_MS);
    COR_V("%s: POST %s/invoke %s: %d", cnP->tag, jP->target.basePath, request, status);
    free(request);

    CorNode* resultP = ((status == 200) && (body != NULL)) ? aasParse(&ka, body) : NULL;

    if (status == 0)
      snprintf(why, sizeof(why), "the operation was not answered: %s", aasHttpError());
    else if (status != 200)
      snprintf(why, sizeof(why), "the server answered %d%s%.300s", status, (body != NULL) ? ": " : "", (body != NULL) ? body : "");
    else if ((resultP == NULL) || (resultP->type != CorObject))
      snprintf(why, sizeof(why), "the server's answer is no OperationResult");
    else
    {
      CorNode* successP = corTreeLookup(resultP, "success");
      CorNode* stateP   = corTreeLookup(resultP, "executionState");
      CorNode* msgsP    = corTreeLookup(resultP, "messages");
      CorNode* msgP     = ((msgsP != NULL) && (msgsP->type == CorArray)) ? msgsP->value.head : NULL;
      CorNode* textP    = ((msgP != NULL) && (msgP->type == CorObject)) ? corTreeLookup(msgP, "text") : NULL;
      bool     failed   = ((successP != NULL) && (successP->type == CorBoolean) && (successP->value.b == false)) ||
                          ((stateP != NULL) && (stateP->type == CorString) && (strcmp(stateP->value.s, "Completed") != 0));

      if (failed == true)
      {
        if ((textP != NULL) && (textP->type == CorString))
          snprintf(why, sizeof(why), "%s", textP->value.s);
        else
          snprintf(why, sizeof(why), "the operation ended %s", ((stateP != NULL) && (stateP->type == CorString)) ? stateP->value.s : "unsuccessfully");
      }
      else
      {
        CorNode* outputP = corTreeObject(&ka, NULL);

        outputAdd(&ka, outputP, corTreeLookup(resultP, "outputArguments"));
        outputAdd(&ka, outputP, corTreeLookup(resultP, "inoutputArguments"));
        output = aasRender(outputP);
      }
    }

    free(body);
  }

  if ((why[0] == 0) && (output == NULL))
    snprintf(why, sizeof(why), "out of memory");

  if (why[0] != 0)
    COR_W("%s: execution '%s' of %s:%d%s failed - %s", cnP->tag, jP->executionId, jP->target.host, jP->target.port, jP->target.basePath, why);

  serviceEnd(cnP, jP->executionId, output, (why[0] != 0) ? why : NULL);

  free(output);
  corAllocBufferReset(&ka, false);
}



// -----------------------------------------------------------------------------
//
// invokerMain - the invocations, one at a time
//
static void* invokerMain(void* arg)
{
  AasConn* cnP = (AasConn*) arg;
  sigpipeBlock();

  Job* jP;

  while ((jP = jobNext(cnP, &cnP->invocations)) != NULL)
  {
    invoke(cnP, jP);
    jobFree(jP);
  }

  return NULL;
}



// -----------------------------------------------------------------------------
//
// queueDrain -
//
static void queueDrain(Queue* qP)
{
  while (qP->head != NULL)
  {
    Job* jP = qP->head;

    qP->head = jP->next;
    jobFree(jP);
  }

  qP->tail  = NULL;
  qP->count = 0;
}



// -----------------------------------------------------------------------------
//
// aasSubmodelChanged -
//
int aasSubmodelChanged(AasConn* cnP, const char* id)
{
  int n = 0;

  pthread_mutex_lock(&cnP->mutex);

  for (int ix = 0; ix < cnP->endpoints; ix++)
  {
    Endpoint* epP = cnP->endpointV[ix];

    for (int lx = 0; lx < epP->leaves; lx++)
    {
      if ((epP->leafV[lx].submodelId != NULL) && (strcmp(epP->leafV[lx].submodelId, id) == 0))
      {
        epP->nextPoll = 0;
        n++;
        break;
      }
    }
  }

  pthread_mutex_unlock(&cnP->mutex);
  return n;
}



// -----------------------------------------------------------------------------
//
// connFree - what aasBridgeOpen got; the threads not running
//
static void connFree(AasConn* cnP)
{
  queueDrain(&cnP->writes);
  queueDrain(&cnP->invocations);

  for (int ix = 0; ix < cnP->endpoints; ix++)
    endpointFree(cnP->endpointV[ix]);

  free(cnP->endpointV);

  if (cnP->authorization  != NULL) free(cnP->authorization);
  if (cnP->name           != NULL) free(cnP->name);
  if (cnP->tag            != NULL) free(cnP->tag);

  aasTlsRelease(&cnP->tls);
  aasTargetRelease(&cnP->target);
  pthread_mutex_destroy(&cnP->mutex);
  pthread_cond_destroy(&cnP->writes.cond);
  pthread_cond_destroy(&cnP->invocations.cond);
  free(cnP);
}



// -----------------------------------------------------------------------------
//
// threadsStop - the threads told to stop, and those started (the first n of poll, writer, invoker) joined
//
static void threadsStop(AasConn* cnP, int started)
{
  pthread_mutex_lock(&cnP->mutex);
  cnP->stop = true;
  pthread_cond_signal(&cnP->writes.cond);
  pthread_cond_signal(&cnP->invocations.cond);
  pthread_mutex_unlock(&cnP->mutex);

  if (started >= 3) pthread_join(cnP->pollThread, NULL);      // after the read in hand: 10 s per request at the most
  if (started >= 1) pthread_join(cnP->writerThread, NULL);
  if (started >= 2) pthread_join(cnP->invokerThread, NULL);   // after the invocation in hand
}



// -----------------------------------------------------------------------------
//
// aasBridgeOpen -
//
AasConn* aasBridgeOpen(const char* name, const char* tag, AasTarget* targetP, AasTargets* targetsP, AasTarget* registryP, const char* authorization, const AasTls* tlsP, const BridgeBroker* brokerP)
{
  AasConn* cnP = calloc(1, sizeof(AasConn));

  if (cnP == NULL)
  {
    aasTargetRelease(targetP);
    return NULL;
  }

  cnP->target          = *targetP;
  cnP->targetsP        = targetsP;
  cnP->registryP       = registryP;
  cnP->brokerP         = brokerP;
  cnP->name            = strdup(name);
  cnP->tag             = strdup(tag);
  cnP->authorization   = (authorization != NULL) ? strdup(authorization) : NULL;
  bool copied          = (cnP->name != NULL) && (cnP->tag != NULL) && ((authorization == NULL) || (cnP->authorization != NULL)) && (aasTlsCopy(&cnP->tls, tlsP) == true);

  pthread_mutex_init(&cnP->mutex, NULL);
  pthread_cond_init(&cnP->writes.cond, NULL);
  pthread_cond_init(&cnP->invocations.cond, NULL);

  int started = 0;

  if (copied == true)
  {
    if (pthread_create(&cnP->writerThread, NULL, writerMain, cnP) == 0)
    {
      started = 1;
      if (pthread_create(&cnP->invokerThread, NULL, invokerMain, cnP) == 0)
      {
        started = 2;
        if (pthread_create(&cnP->pollThread, NULL, pollMain, cnP) == 0)
          started = 3;
      }
    }
  }

  if (started < 3)
  {
    threadsStop(cnP, started);
    connFree(cnP);
    return NULL;
  }

  cnP->threads = true;
  return cnP;
}



// -----------------------------------------------------------------------------
//
// aasBridgeClose -
//
void aasBridgeClose(AasConn* cnP, const char* why)
{
  if (cnP == NULL)
    return;

  if (cnP->threads == true)
    threadsStop(cnP, 3);

  //
  // The invocations no thread will run: each one's execution ended, failed - but at the plugin's close (no why), the
  // broker on its way out
  //
  for (Job* jP = cnP->invocations.head; (jP != NULL) && (why != NULL); jP = jP->next)
    serviceEnd(cnP, jP->executionId, NULL, why);

  connFree(cnP);
}



// -----------------------------------------------------------------------------
//
// aasEndpointAdd -
//
int aasEndpointAdd(AasConn* cnP, const char* root, BridgeDirection direction, int64_t pollMs)
{
  if (root[0] == 0)
    return BRIDGE_BAD_INPUT;

  pthread_mutex_lock(&cnP->mutex);

  Endpoint* epP = endpointFind(cnP, root);
  int       r   = BRIDGE_OK;

  if (epP != NULL)
  {
    epP->direction = direction;
    epP->pollMs    = pollMs;
  }
  else
  {
    Endpoint** v = realloc(cnP->endpointV, (cnP->endpoints + 1) * sizeof(Endpoint*));

    epP = calloc(1, sizeof(Endpoint));

    if (v != NULL)
      cnP->endpointV = v;

    if ((v == NULL) || (epP == NULL) || ((epP->root = strdup(root)) == NULL))
    {
      free(epP);
      r = BRIDGE_ERR;
    }
    else
    {
      epP->direction  = direction;
      epP->pollMs     = pollMs;
      epP->nextPoll   = 0;                            // read at once
      epP->lastStatus = -1;
      cnP->endpointV[cnP->endpoints++] = epP;
    }
  }

  pthread_mutex_unlock(&cnP->mutex);
  return r;
}



// -----------------------------------------------------------------------------
//
// aasEndpointDel -
//
int aasEndpointDel(AasConn* cnP, const char* root)
{
  pthread_mutex_lock(&cnP->mutex);

  bool found = false;

  for (int ix = 0; ix < cnP->endpoints; ix++)
  {
    if (strcmp(cnP->endpointV[ix]->root, root) == 0)
    {
      endpointFree(cnP->endpointV[ix]);
      cnP->endpointV[ix] = cnP->endpointV[--cnP->endpoints];
      found         = true;
      break;
    }
  }

  pthread_mutex_unlock(&cnP->mutex);
  return (found == true) ? BRIDGE_OK : BRIDGE_NOT_FOUND;
}



// -----------------------------------------------------------------------------
//
// aasPayloadCheck -
//
int aasPayloadCheck(AasConn* cnP, const char* endpoint, const char* attribute, const char* json, char* reasonBuf, int reasonBufLen)
{
  (void) attribute;

  pthread_mutex_lock(&cnP->mutex);

  AasLeaf*    leafP     = leafFind(cnP, endpoint, NULL);
  AasLeafKind kind      = (leafP != NULL) ? leafP->kind : AasLeafReadOnly;
  bool        typed     = (leafP != NULL) && (leafP->valueType != NULL);
  char*       valueType = (typed == true) ? strdup(leafP->valueType) : NULL;

  pthread_mutex_unlock(&cnP->mutex);

  if ((typed == true) && (valueType == NULL))
  {
    snprintf(reasonBuf, reasonBufLen, "out of memory");
    return BRIDGE_ERR;
  }

  if (kind == AasLeafReadOnly)                        // no leaf (a container's attribute, a Relationship), or not one that is written
  {
    free(valueType);
    return BRIDGE_OK;
  }

  CorAlloc ka;
  char     kaBuf[4096];

  corAllocBufferInit(&ka, kaBuf, sizeof(kaBuf), 16 * 1024, NULL, "aas check");

  CorNode*    valueP = aasParse(&ka, json);
  const char* why    = (valueP != NULL) ? aasValueCheck(kind, valueType, valueP, reasonBuf, reasonBufLen) : "not JSON";

  if ((why != NULL) && (why != reasonBuf))
    snprintf(reasonBuf, reasonBufLen, "%s", why);

  free(valueType);
  corAllocBufferReset(&ka, false);

  return (why == NULL) ? BRIDGE_OK : BRIDGE_BAD_INPUT;
}



// -----------------------------------------------------------------------------
//
// aasPublish -
//
int aasPublish(AasConn* cnP, const char* nodeId, const char* json)
{
  pthread_mutex_lock(&cnP->mutex);

  Endpoint*   epP        = NULL;
  AasLeaf*    leafP      = leafFind(cnP, nodeId, &epP);
  bool        both       = (leafP != NULL) && (epP->direction == BridgeDirectionBoth);
  AasLeafKind kind       = (leafP != NULL) ? leafP->kind : AasLeafReadOnly;
  char*       valueType  = ((both == true) && (leafP->valueType != NULL)) ? strdup(leafP->valueType) : NULL;
  char*       submodelId = ((both == true) && (leafP->submodelId != NULL)) ? strdup(leafP->submodelId) : NULL;
  char*       path       = ((both == true) && (leafP->path != NULL)) ? strdup(leafP->path) : NULL;
  AasTarget*  serverP    = (leafP != NULL) ? leafP->serverP : NULL;
  bool        copied     = (both == false) || (((leafP->valueType  == NULL) || (valueType  != NULL)) &&
                                               ((leafP->submodelId == NULL) || (submodelId != NULL)) &&
                                               ((leafP->path       == NULL) || (path       != NULL)));

  pthread_mutex_unlock(&cnP->mutex);

  int r = BRIDGE_OK;

  if (both == false)
    r = BRIDGE_NOT_FOUND;
  else if (copied == false)
    r = BRIDGE_ERR;
  else if (kind == AasLeafReadOnly)
  {
    COR_W("%s: a write to '%s' refused - the element is not written back (a File, a Blob, the shell's assetInformation)", cnP->tag, nodeId);
    r = BRIDGE_UNSUPPORTED;
  }

  CorAlloc ka;
  char     kaBuf[4096];
  Job*     jP = NULL;

  corAllocBufferInit(&ka, kaBuf, sizeof(kaBuf), 16 * 1024, NULL, "aas publish");

  if (r == BRIDGE_OK)
  {
    char        why[256];
    CorNode*    valueP = aasParse(&ka, json);
    const char* bad    = (valueP != NULL) ? aasValueCheck(kind, valueType, valueP, why, sizeof(why)) : "not JSON";

    if (bad != NULL)
    {
      COR_W("%s: a write to '%s' refused - %s: %s", cnP->tag, nodeId, bad, json);
      r = BRIDGE_BAD_INPUT;
    }
    else if ((jP = calloc(1, sizeof(Job))) != NULL)
    {
      char* b64     = aasBase64Url(submodelId);
      char* pathEnc = aasPathEncode(path);
      int   len     = ((b64 != NULL) && (pathEnc != NULL)) ? (int) (strlen(b64) + strlen(pathEnc) + 64) : 0;

      jP->leafId = strdup(nodeId);
      jP->path   = (len > 0) ? malloc(len) : NULL;
      jP->body     = aasValueOnly(&ka, kind, valueP);
      jP->bodyText = aasValueOnlyText(&ka, kind, valueP);
      jP->echo   = aasValueAsRead(&ka, kind, valueType, valueP);

      jP->list    = (kind == AasLeafList);
      jP->serverP = serverP;

      if (jP->path != NULL)
        snprintf(jP->path, len, "/submodels/%s/submodel-elements/%s%s", b64, pathEnc, (jP->list == true) ? "" : "/$value");

      free(b64);
      free(pathEnc);

      if ((jP->leafId == NULL) || (jP->path == NULL) || (jP->body == NULL))
        r = BRIDGE_ERR;
    }
    else
      r = BRIDGE_ERR;
  }

  if (r == BRIDGE_ERR)
    COR_E("%s: a write to '%s' refused - out of memory", cnP->tag, nodeId);
  else if (r == BRIDGE_OK)
  {
    pthread_mutex_lock(&cnP->mutex);

    jP->sequence = ++cnP->sequence;

    bool queued = jobAdd(cnP, &cnP->writes, jP);

    if ((queued == true) && (leafFind(cnP, nodeId, &epP) != NULL))
      epP->generation++;                              // a read across the write compares no values

    pthread_mutex_unlock(&cnP->mutex);

    if (queued == false)
    {
      COR_E("%s: a write to '%s' refused - the queue is full (%d)", cnP->tag, nodeId, QUEUE_MAX);
      r = BRIDGE_ERR;
    }
    else
      jP = NULL;
  }

  if (jP != NULL)
    jobFree(jP);

  free(valueType);
  free(submodelId);
  free(path);
  corAllocBufferReset(&ka, false);

  return r;
}



// -----------------------------------------------------------------------------
//
// aasServiceExecute -
//
int aasServiceExecute(AasConn* cnP, const char* url, const char* executionId, const char* inputJson)
{
  if ((strncmp(url, "aas+http://", 11) != 0) && (strncmp(url, "aas+https://", 12) != 0))
    return BRIDGE_NOT_FOUND;

  const char* httpUrl = &url[4];

  if (strstr(httpUrl, "/submodel-elements/") == NULL)
  {
    COR_W("%s: '%s' is no Operation - aas+http[s]://<server>/submodels/<id>/submodel-elements/<idShortPath>", cnP->tag, url);
    return BRIDGE_NOT_FOUND;
  }

  Job* jP = calloc(1, sizeof(Job));

  if (jP == NULL)
    return BRIDGE_ERR;

  //
  // Its own target, the base path the Operation's path. The server's credentials - the Authorization, the
  // OAuth2 token, the plugin's certificate - only to the server's host
  //
  AasTls      other = { cnP->tls.caFile, cnP->tls.insecure, NULL, NULL };
  const char* why   = aasTargetInit(&jP->target, httpUrl, NULL, &other);
  bool        own   = (why == NULL) && (strcasecmp(jP->target.host, cnP->target.host) == 0) && (jP->target.port == cnP->target.port) && (jP->target.tls == cnP->target.tls);

  if ((own == true) && (cnP->tls.clientCert != NULL))
  {
    aasTargetRelease(&jP->target);
    why = aasTargetInit(&jP->target, httpUrl, NULL, &cnP->tls);
  }

  if ((own == true) && (why == NULL))
  {
    if (cnP->authorization != NULL)
      snprintf(jP->target.authorization, sizeof(jP->target.authorization), "%s", cnP->authorization);
    jP->target.oauthP = cnP->target.oauthP;
  }

  if (why != NULL)
  {
    COR_W("%s: '%s': %s", cnP->tag, url, why);
    jobFree(jP);
    return BRIDGE_NOT_FOUND;
  }

  jP->executionId = strdup(executionId);
  jP->input       = strdup((inputJson != NULL) ? inputJson : "{}");

  if ((jP->executionId == NULL) || (jP->input == NULL))
  {
    jobFree(jP);
    return BRIDGE_ERR;
  }

  pthread_mutex_lock(&cnP->mutex);
  bool queued = jobAdd(cnP, &cnP->invocations, jP);
  pthread_mutex_unlock(&cnP->mutex);

  if (queued == false)
  {
    COR_E("%s: execution '%s' refused - the queue is full (%d)", cnP->tag, executionId, QUEUE_MAX);
    jobFree(jP);
    return BRIDGE_ERR;
  }

  return BRIDGE_OK;
}



// -----------------------------------------------------------------------------
//
// aasServes -
//
int aasServes(AasConn* cnP, const char* httpUrl)
{
  AasTarget*  tP   = &cnP->target;
  const char* rest = NULL;

  if (strncmp(httpUrl, "https://", 8) == 0)
    rest = (tP->tls == true) ? &httpUrl[8] : NULL;
  else if (strncmp(httpUrl, "http://", 7) == 0)
    rest = (tP->tls == false) ? &httpUrl[7] : NULL;

  if (rest == NULL)
    return -1;

  size_t hostLen = strcspn(rest, ":/");

  if ((hostLen != strlen(tP->host)) || (strncasecmp(rest, tP->host, hostLen) != 0))
    return -1;

  rest = &rest[hostLen];

  long port = (tP->tls == true) ? 443 : 80;

  if (*rest == ':')
  {
    char* end = NULL;

    port = strtol(&rest[1], &end, 10);
    rest = end;
  }

  if (port != tP->port)
    return -1;

  int baseLen = strlen(tP->basePath);

  if ((strncmp(rest, tP->basePath, baseLen) != 0) || ((rest[baseLen] != '/') && (rest[baseLen] != 0)))
    return -1;

  return baseLen;
}



// -----------------------------------------------------------------------------
//
// aasSameServer -
//
bool aasSameServer(AasConn* aP, AasConn* bP)
{
  AasTarget* tP = &aP->target;
  AasTarget* uP = &bP->target;

  return (tP->tls == uP->tls) && (tP->port == uP->port) && (strcasecmp(tP->host, uP->host) == 0) && (strcmp(tP->basePath, uP->basePath) == 0);
}



// -----------------------------------------------------------------------------
//
// listRead - GET /shells or /submodels: the "result" array of a page (the API pages them, cursor in
// paging_metadata) - the pages followed, up to 100. NULL: why in errBuf
//
static CorNode* listRead(AasConn* cnP, CorAlloc* kaP, const char* path, int timeoutMs, char* errBuf, int errBufLen)
{
  CorNode* allP   = corTreeArray(kaP, NULL);
  char*    cursor = NULL;

  for (int page = 0; page < 100; page++)
  {
    char  url[2048];
    char* body = NULL;

    if (snprintf(url, sizeof(url), "%s%s%s", path, (cursor != NULL) ? "?cursor=" : "", (cursor != NULL) ? cursor : "") >= (int) sizeof(url))
    {
      snprintf(errBuf, errBufLen, "GET %s: the cursor of page %d is too long", path, page + 1);
      return NULL;
    }

    int      status = aasRequest(&cnP->target, "GET", url, NULL, &body, timeoutMs);
    CorNode* rootP  = ((status == 200) && (body != NULL)) ? aasParse(kaP, body) : NULL;

    free(body);

    if (status == 0)
    {
      snprintf(errBuf, errBufLen, "GET %s: %s", path, aasHttpError());
      return NULL;
    }

    if ((status != 200) || (rootP == NULL))
    {
      snprintf(errBuf, errBufLen, "GET %s: %d", path, status);
      return NULL;
    }

    CorNode* resultP = (rootP->type == CorObject) ? corTreeLookup(rootP, "result") : rootP;

    if ((resultP == NULL) || (resultP->type != CorArray))
    {
      snprintf(errBuf, errBufLen, "GET %s: no 'result' array", path);
      return NULL;
    }

    while (resultP->value.head != NULL)
    {
      CorNode* itemP = resultP->value.head;

      resultP->value.head = itemP->next;
      itemP->next         = NULL;
      corTreeChildAdd(allP, itemP);
    }

    CorNode* pagingP = (rootP->type == CorObject) ? corTreeLookup(rootP, "paging_metadata") : NULL;
    CorNode* cursorP = ((pagingP != NULL) && (pagingP->type == CorObject)) ? corTreeLookup(pagingP, "cursor") : NULL;

    if ((cursorP == NULL) || (cursorP->type != CorString) || (cursorP->value.s[0] == 0))
      break;

    char* enc = aasPathEncode(cursorP->value.s);

    cursor = (enc != NULL) ? corAllocStrdup(kaP, enc) : NULL;
    free(enc);

    if (cursor == NULL)
    {
      snprintf(errBuf, errBufLen, "out of memory");
      return NULL;
    }
  }

  return allP;
}



// -----------------------------------------------------------------------------
//
// inventoryItem - a shell or a submodel as the inventory lists it: id, idShort, semanticId, submodels
//
static CorNode* inventoryItem(CorAlloc* kaP, CorNode* itemP, bool shell)
{
  CorNode* idP      = (itemP->type == CorObject) ? corTreeLookup(itemP, "id") : NULL;
  CorNode* idShortP = (idP != NULL) ? corTreeLookup(itemP, "idShort") : NULL;

  if ((idP == NULL) || (idP->type != CorString))
    return NULL;

  CorNode* outP = corTreeObject(kaP, NULL);

  corTreeChildAdd(outP, corTreeString(kaP, "id", idP->value.s));
  if ((idShortP != NULL) && (idShortP->type == CorString))
    corTreeChildAdd(outP, corTreeString(kaP, "idShort", idShortP->value.s));

  CorNode* semP  = corTreeLookup(itemP, "semanticId");
  CorNode* keysP = ((semP != NULL) && (semP->type == CorObject)) ? corTreeLookup(semP, "keys") : NULL;
  CorNode* keyP  = ((keysP != NULL) && (keysP->type == CorArray)) ? keysP->value.head : NULL;
  CorNode* valP  = ((keyP != NULL) && (keyP->type == CorObject)) ? corTreeLookup(keyP, "value") : NULL;

  if ((valP != NULL) && (valP->type == CorString))
    corTreeChildAdd(outP, corTreeString(kaP, "semanticId", valP->value.s));

  if (shell == true)
  {
    CorNode* refsP = corTreeLookup(itemP, "submodels");
    CorNode* smsP  = corTreeArray(kaP, "submodels");

    for (CorNode* refP = ((refsP != NULL) && (refsP->type == CorArray)) ? refsP->value.head : NULL; refP != NULL; refP = refP->next)
    {
      CorNode* rkeysP = (refP->type == CorObject) ? corTreeLookup(refP, "keys") : NULL;
      CorNode* firstP = ((rkeysP != NULL) && (rkeysP->type == CorArray)) ? rkeysP->value.head : NULL;
      CorNode* smIdP  = ((firstP != NULL) && (firstP->type == CorObject)) ? corTreeLookup(firstP, "value") : NULL;

      if ((smIdP != NULL) && (smIdP->type == CorString))
        corTreeChildAdd(smsP, corTreeString(kaP, NULL, smIdP->value.s));
    }

    corTreeChildAdd(outP, smsP);
  }

  return outP;
}



// -----------------------------------------------------------------------------
//
// aasInventory -
//
int aasInventory(AasConn* cnP, const char* from, int depth, int timeoutMs, char** jsonP, char* errBuf, int errBufLen)
{
  (void) depth;                                       // a model is read whole: a shell is not that deep

  CorAlloc ka;
  char     kaBuf[16 * 1024];
  int      r = BRIDGE_OK;

  *jsonP = NULL;
  corAllocBufferInit(&ka, kaBuf, sizeof(kaBuf), 256 * 1024, NULL, "aas inventory");

  if (from != NULL)
  {
    AasRead read;
    int     status = aasModelRead(&cnP->target, cnP->registryP, cnP->targetsP, &ka, from, &read, errBuf, errBufLen);

    if (status == 200)
    {
      *jsonP = aasRender(corTreeLookup(read.sampleP, "model"));
      aasReadRelease(&read);
    }
    else
      r = (status == 404) ? BRIDGE_NOT_FOUND : BRIDGE_ERR;
  }
  else
  {
    CorNode* shellsP    = listRead(cnP, &ka, "/shells", timeoutMs, errBuf, errBufLen);
    CorNode* submodelsP = (shellsP != NULL) ? listRead(cnP, &ka, "/submodels", timeoutMs, errBuf, errBufLen) : NULL;

    if (submodelsP == NULL)
      r = BRIDGE_ERR;
    else
    {
      CorNode* outP   = corTreeObject(&ka, NULL);
      CorNode* shOutP = corTreeArray(&ka, "shells");
      CorNode* smOutP = corTreeArray(&ka, "submodels");

      for (CorNode* itemP = shellsP->value.head; itemP != NULL; itemP = itemP->next)
      {
        CorNode* oneP = inventoryItem(&ka, itemP, true);

        if (oneP != NULL)
          corTreeChildAdd(shOutP, oneP);
      }

      for (CorNode* itemP = submodelsP->value.head; itemP != NULL; itemP = itemP->next)
      {
        CorNode* oneP = inventoryItem(&ka, itemP, false);

        if (oneP != NULL)
          corTreeChildAdd(smOutP, oneP);
      }

      corTreeChildAdd(outP, shOutP);
      corTreeChildAdd(outP, smOutP);
      *jsonP = aasRender(outP);
    }
  }

  if ((r == BRIDGE_OK) && (*jsonP == NULL))
  {
    snprintf(errBuf, errBufLen, "out of memory");
    r = BRIDGE_ERR;
  }

  corAllocBufferReset(&ka, false);
  return r;
}
