//
// FILE            aasBridgeTest.c
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// A Bridge's connection: models read again and what of them is handed over, writes, Operations and the inventory
//
// Its AssetChannel is submodel M (TQ in base64url); a poll every 50 ms, or one an hour when a test wants no other than its own
//
#include <pthread.h>                                  // pthread_mutex_*
#include <stdio.h>                                    // snprintf
#include <stdlib.h>                                   // free
#include <string.h>                                   // memset, strstr
#include <unistd.h>                                   // usleep

#include "../../src/aasBridge.h"                      // aasBridge*, aasEndpoint*, aasPublish, ...
#include "../../src/aasModel.h"                       // aasBase64Url
#include "mocks.h"                                    // *Mock
#include "aasTest.h"                                  // server*

#define PROP(name, type, value)  "{\"modelType\":\"Property\",\"idShort\":\"" name "\",\"valueType\":\"" type "\",\"value\":\"" value "\"}"
#define SUBMODEL(elements)       "{\"id\":\"M\",\"submodelElements\":[" elements "]}"
#define READ                     "GET /submodels/TQ"
#define ELEMENT(path)            "/submodels/TQ/submodel-elements/" path
#define HOUR                     3600000

static AasConn*    connP;
static AasTargets* targetsP;



static void connStart(const char* url, const char* authorization)
{
  AasTls    tls = { NULL, true, serverPem[0] != 0 ? serverPem : NULL, NULL };
  AasTarget target;

  COR_CHECK(aasTargetInit(&target, url, authorization, &tls) == NULL);
  targetsP = aasTargetsCreate();
  COR_CHECK_INT(aasTargetsHome(targetsP, &target, &tls), true);
  connP = aasBridgeOpen("b", "aas 'b'", &target, targetsP, NULL, authorization, &tls, &testBroker);
  COR_CHECK(connP != NULL);
}

static void connEnd(void)
{
  aasBridgeClose(connP, NULL);
  aasTargetsRelease(targetsP);
  serverEnd();
}

//
// channelStart - submodel M an AssetChannel, and its model handed over
//
static void channelStart(const char* submodel, BridgeDirection direction, int64_t pollMs)
{
  serverStart(false);
  connStart(serverUrl, NULL);
  serverAnswers(READ, 200, submodel);
  COR_CHECK_INT(aasEndpointAdd(connP, "M", direction, pollMs), BRIDGE_OK);
  COR_CHECK(testBrokerAwait("sampleIn b M {\"model\":", 2000));
}

//
// times - how often the broker has been told this
//
static int times(const char* text)
{
  int n = 0;

  for (const char* p = testBrokerSaid(); (p = strstr(p, text)) != NULL; p++)
    n++;
  return n;
}

//
// moreReads - this many whole reads of M from now on
//
static void moreReads(int n)
{
  serverForget();
  COR_CHECK(serverAwait(READ, n + 1, 3000));
}



COR_TEST(aModelThenItsValues)
{
  channelStart(SUBMODEL(PROP("P", "xs:int", "1") "," PROP("Q", "xs:string", "a")), BridgeDirectionIn, 50);
  COR_CHECK(strncmp(testBrokerSaid(), "channelStatusIn b M 0 -\nsampleIn b M {\"model\":{\"node\":\"submodel\",\"id\":\"M\"", 71) == 0);

  moreReads(2);
  COR_CHECK_INT(times("sampleIn"), 1);                // nothing changed

  serverAnswers(READ, 200, SUBMODEL(PROP("P", "xs:int", "2") "," PROP("Q", "xs:string", "a")));
  COR_CHECK(testBrokerAwait("sampleIn b M {\"values\":[{\"id\":\"M#P\",\"value\":2,\"sourceTime\":\"20", 2000));
  moreReads(2);
  COR_CHECK_INT(times("sampleIn"), 2);

  serverAnswers(READ, 200, SUBMODEL(PROP("P", "xs:int", "2")));   // the structure
  COR_CHECK(testBrokerAwait("\"children\":[{\"node\":\"property\",\"id\":\"M#P\",\"name\":\"P\",\"value\":2}]}}", 2000));
  moreReads(1);
  COR_CHECK_INT(times("sampleIn b M {\"model\":"), 2);
  COR_CHECK_INT(times("channelStatusIn"), 1);
  connEnd();
}



//
// The structure is the same when only an element's valueType changes, or a Property becomes a Range: a write is checked, and
// sent, as the element is now
//
COR_TEST(anElementOfAnotherType)
{
  char reason[256];

  channelStart(SUBMODEL(PROP("P", "xs:int", "1")), BridgeDirectionBoth, 50);
  COR_CHECK_INT(aasPayloadCheck(connP, "M#P", "P", "\"a\"", reason, sizeof(reason)), BRIDGE_BAD_INPUT);
  COR_CHECK_STR(reason, "not an xs:int");

  serverAnswers(READ, 200, SUBMODEL(PROP("P", "xs:string", "b")));
  COR_CHECK(testBrokerAwait("{\"values\":[{\"id\":\"M#P\",\"value\":\"b\"", 2000));
  COR_CHECK_INT(aasPayloadCheck(connP, "M#P", "P", "\"a\"", reason, sizeof(reason)), BRIDGE_OK);

  serverAnswers(READ, 200, SUBMODEL("{\"modelType\":\"Range\",\"idShort\":\"P\",\"valueType\":\"xs:int\",\"min\":\"1\"}"));
  COR_CHECK(testBrokerAwait("\"value\":{\"min\":1}", 2000));
  COR_CHECK_INT(aasPayloadCheck(connP, "M#P", "P", "{\"max\":7}", reason, sizeof(reason)), BRIDGE_OK);
  connEnd();
}



COR_TEST(aServerThatFailsAndIsBack)
{
  channelStart(SUBMODEL(PROP("P", "xs:int", "1")), BridgeDirectionIn, 50);

  serverAnswers(READ, 503, "{}");
  COR_CHECK(testBrokerAwait("channelStatusIn b M 1 GET /submodels/TQ: 503\n", 2000));
  moreReads(2);
  COR_CHECK_INT(times(" M 1 "), 1);                   // said once
  serverAnswers(READ, 401, "{}");
  COR_CHECK(testBrokerAwait("channelStatusIn b M 1 GET /submodels/TQ: 401\n", 2000));

  serverAnswers(READ, 200, SUBMODEL(PROP("P", "xs:int", "1")));
  moreReads(1);
  COR_CHECK_INT(times("channelStatusIn b M 0 -\n"), 2);
  COR_CHECK_INT(times("sampleIn"), 1);

  testBroker.abiVersion = 11;                         // a broker with no channelStatusIn
  testBrokerForget();
  serverAnswers(READ, 503, "{}");
  moreReads(2);
  COR_CHECK_STR(testBrokerSaid(), "");
  connEnd();
}



//
// An event (aasSubmodelChanged) that comes while the model is read: the read may have been before the change it tells of
//
static int hooked;

static void eventDuringARead(const char* request)
{
  if ((strcmp(request, READ) == 0) && (hooked++ == 0))
    COR_CHECK_INT(aasSubmodelChanged(connP, "M"), 1);
}

COR_TEST(anEventDuringARead)
{
  channelStart(SUBMODEL(PROP("P", "xs:int", "1")), BridgeDirectionIn, HOUR);
  serverForget();
  COR_CHECK_INT(aasSubmodelChanged(connP, "X"), 0);
  serverHook = eventDuringARead;
  COR_CHECK_INT(aasSubmodelChanged(connP, "M"), 1);
  COR_CHECK(serverAwait(READ, 2, 2000));
  usleep(150 * 1000);
  COR_CHECK(serverAwait(READ, 3, 0) == false);        // two events, two reads
  connEnd();
}



static void deletedDuringARead(const char* request)
{
  if ((strcmp(request, READ) == 0) && (hooked++ == 0))
    COR_CHECK_INT(aasEndpointDel(connP, "M"), BRIDGE_OK);
}

COR_TEST(aChannelDeletedDuringItsRead)
{
  serverStart(false);
  connStart(serverUrl, NULL);
  serverAnswers(READ, 200, SUBMODEL(""));
  serverHook = deletedDuringARead;
  COR_CHECK_INT(aasEndpointAdd(connP, "M", BridgeDirectionIn, 50), BRIDGE_OK);
  COR_CHECK_INT(aasEndpointAdd(connP, "", BridgeDirectionIn, 50), BRIDGE_BAD_INPUT);
  COR_CHECK(serverAwait(READ, 1, 2000));
  usleep(150 * 1000);
  COR_CHECK(serverAwait(READ, 2, 0) == false);
  COR_CHECK_STR(testBrokerSaid(), "");
  COR_CHECK_INT(aasEndpointDel(connP, "M"), BRIDGE_NOT_FOUND);
  connEnd();
}



//
// What did not get there is not "the last value": no memory for a sample, a broker that could not store it
//
COR_TEST(aSampleThatWasNotHandedOver)
{
  static char submodel[2][50 * 1024];
  static char value[20001];

  memset(value, 'v', 20000);
  for (int ix = 0; ix < 2; ix++)
  {
    value[0] = 'a' + ix;
    snprintf(submodel[ix], sizeof(submodel[ix]), SUBMODEL(PROP("P", "xs:string", "%s") "," PROP("Q", "xs:string", "%s")), value, value);
  }

  serverStart(false);
  connStart(serverUrl, NULL);
  serverAnswers(READ, 200, submodel[0]);
  noMemoryFrom = 35 * 1024;                           // two values, not one
  noMemoryTo   = 200 * 1024;
  mallocMock   = noMemory;
  COR_CHECK_INT(aasEndpointAdd(connP, "M", BridgeDirectionIn, 50), BRIDGE_OK);
  COR_CHECK(testBrokerAwait("channelStatusIn b M 0 -", 2000));
  moreReads(1);
  COR_CHECK_INT(times("sampleIn"), 0);
  mallocMock = NULL;
  COR_CHECK(testBrokerAwait("sampleIn b M {\"model\":", 2000));

  testBrokerForget();
  mallocMock = noMemory;
  serverAnswers(READ, 200, submodel[1]);
  moreReads(2);
  COR_CHECK_INT(times("sampleIn"), 0);
  mallocMock = NULL;
  COR_CHECK(testBrokerAwait("\"value\":\"bvv", 2000));

  testBrokerAnswer = BRIDGE_ERR;
  testBrokerForget();
  serverAnswers(READ, 200, SUBMODEL(PROP("P", "xs:int", "1")));
  COR_CHECK(testBrokerAwait("\"value\":1}", 2000));
  testBrokerAnswer = BRIDGE_OK;
  testBrokerForget();
  COR_CHECK(testBrokerAwait("\"value\":1}", 2000));     // again

  testBrokerAnswer = BRIDGE_BAD_INPUT;                  // refused: not again
  serverAnswers(READ, 200, SUBMODEL(PROP("P", "xs:int", "2")));
  COR_CHECK(testBrokerAwait("\"value\":2,", 2000));
  moreReads(2);
  COR_CHECK_INT(times("\"value\":2"), 1);
  testBrokerAnswer = BRIDGE_OK;
  connEnd();
}



// -----------------------------------------------------------------------------
//
// Writes
//
COR_TEST(aWriteIsNoChange)
{
  channelStart(SUBMODEL(PROP("P", "xs:double", "1") ",{\"modelType\":\"MultiLanguageProperty\",\"idShort\":\"L\",\"value\":[{\"language\":\"en\",\"text\":\"a\"}]}"), BridgeDirectionBoth, 50);
  serverAnswers("PATCH " ELEMENT("P/$value"), 204, "");
  serverAnswers("PATCH " ELEMENT("L/$value"), 204, "");

  serverAnswers(READ, 200, SUBMODEL(PROP("P", "xs:double", "2.5") ",{\"modelType\":\"MultiLanguageProperty\",\"idShort\":\"L\",\"value\":[{\"language\":\"en\",\"text\":\"b\"}]}"));
  COR_CHECK(testBrokerAwait("\"values\"", 2000));
  testBrokerForget();
  serverForget();
  COR_CHECK_INT(aasPublish(connP, "M#P", "3.5"), BRIDGE_OK);
  COR_CHECK_INT(aasPublish(connP, "M#L", "{\"en\":\"c\"}"), BRIDGE_OK);
  COR_CHECK(serverAwait("PATCH " ELEMENT("P/$value") " 3.5\n", 1, 2000));
  COR_CHECK(serverAwait("PATCH " ELEMENT("L/$value") " [{\"en\":\"c\"}]\n", 1, 2000));
  connEnd();
}



//
// taken - a server that keeps what is written: P is 7 from then on
//
static void taken(const char* request)
{
  if (strncmp(request, "PATCH", 5) == 0)
    serverAnswers(READ, 200, SUBMODEL(PROP("P", "xs:int", "7")));
}

COR_TEST(aWriteTakenIsNotHandedBack)
{
  channelStart(SUBMODEL(PROP("P", "xs:int", "1")), BridgeDirectionBoth, 50);
  serverHook = taken;
  serverAnswers("PATCH " ELEMENT("P/$value"), 200, "");
  testBrokerForget();
  COR_CHECK_INT(aasPublish(connP, "M#P", "7"), BRIDGE_OK);
  COR_CHECK(serverAwait("PATCH", 1, 2000));
  moreReads(2);
  COR_CHECK_STR(testBrokerSaid(), "");
  connEnd();
}



//
// A client's write that comes while a change is handed over - the change's value takes its place in the broker. The server has the
// client's: the next read hands it over, though it is what was written
//
static BridgeBroker crossingBroker;

static int crossingSampleIn(const char* bridgeName, const char* endpoint, const char* json, int64_t publishTime)
{
  if (strstr(json, "\"value\":2,") != NULL)
  {
    COR_CHECK_INT(aasPublish(connP, "M#P", "7"), BRIDGE_OK);
    COR_CHECK(serverAwait("PATCH", 1, 2000));
  }

  return testBroker.sampleIn(bridgeName, endpoint, json, publishTime);
}

COR_TEST(aWriteThatCrossesAChange)
{
  AasTls    tls = { NULL, false, NULL, NULL };
  AasTarget target;

  crossingBroker          = testBroker;
  crossingBroker.sampleIn = crossingSampleIn;

  serverStart(false);
  COR_CHECK(aasTargetInit(&target, serverUrl, NULL, NULL) == NULL);
  targetsP = aasTargetsCreate();
  connP    = aasBridgeOpen("b", "b", &target, targetsP, NULL, NULL, &tls, &crossingBroker);
  serverAnswers(READ, 200, SUBMODEL(PROP("P", "xs:int", "1")));
  serverAnswers("PATCH " ELEMENT("P/$value"), 204, "");
  COR_CHECK_INT(aasEndpointAdd(connP, "M", BridgeDirectionBoth, HOUR), BRIDGE_OK);
  COR_CHECK(testBrokerAwait("sampleIn b M {\"model\":", 2000));
  serverHook = taken;
  serverAnswers(READ, 200, SUBMODEL(PROP("P", "xs:int", "2")));
  COR_CHECK_INT(aasSubmodelChanged(connP, "M"), 1);
  COR_CHECK(testBrokerAwait("\"value\":2,", 3000));
  COR_CHECK(testBrokerAwait("\"value\":7", 2000));
  connEnd();
}



//
// ... and one that was queued before the change was read, and gets to the server after it: the writer waits at its connect
//
static pthread_t       threadV[3];                    // writer, invoker, poll
static int             threads;
static pthread_mutex_t writerGate = PTHREAD_MUTEX_INITIALIZER;

static int threadKept(pthread_t* tidP, const pthread_attr_t* attrP, void* (*func)(void*), void* arg)
{
  int r = __real_pthread_create(tidP, attrP, func, arg);

  if (threads < 3)
    threadV[threads++] = *tidP;
  return r;
}

static int writerWaits(int fd, const struct sockaddr* addrP, socklen_t len)
{
  if (pthread_equal(pthread_self(), threadV[0]))
  {
    pthread_mutex_lock(&writerGate);
    pthread_mutex_unlock(&writerGate);
  }

  return __real_connect(fd, addrP, len);
}

COR_TEST(aChangeReadWhileAWriteWaits)
{
  serverStart(false);
  pthread_createMock = threadKept;
  connStart(serverUrl, NULL);
  connectMock = writerWaits;
  serverAnswers(READ, 200, SUBMODEL(PROP("P", "xs:int", "1")));
  serverAnswers("PATCH " ELEMENT("P/$value"), 204, "");
  COR_CHECK_INT(aasEndpointAdd(connP, "M", BridgeDirectionBoth, 50), BRIDGE_OK);
  COR_CHECK(testBrokerAwait("sampleIn b M {\"model\":", 2000));

  pthread_mutex_lock(&writerGate);
  COR_CHECK_INT(aasPublish(connP, "M#P", "7"), BRIDGE_OK);
  serverAnswers(READ, 200, SUBMODEL(PROP("P", "xs:int", "2")));
  COR_CHECK(testBrokerAwait("\"value\":2,", 2000));
  serverHook = taken;
  pthread_mutex_unlock(&writerGate);
  COR_CHECK(testBrokerAwait("\"value\":7,", 2000));
  connEnd();
}



COR_TEST(aWriteRefusedIsReadBack)
{
  channelStart(SUBMODEL(PROP("P", "xs:string", "a")), BridgeDirectionBoth, HOUR);

  serverAnswers("PATCH " ELEMENT("P/$value"), 400, "no");
  testBrokerForget();
  COR_CHECK_INT(aasPublish(connP, "M#P", "\"b\""), BRIDGE_OK);
  COR_CHECK(testBrokerAwait("{\"values\":[{\"id\":\"M#P\",\"value\":\"a\"", 2000));

  testBrokerForget();
  serverForget();
  serverRaw("");                                      // no answer
  COR_CHECK_INT(aasPublish(connP, "M#P", "\"c\""), BRIDGE_OK);
  COR_CHECK(testBrokerAwait("{\"values\":[{\"id\":\"M#P\",\"value\":\"a\"", 2000));
  COR_CHECK_INT(times("sampleIn"), 1);
  COR_CHECK(strncmp(serverAsked(), "PATCH " ELEMENT("P/$value") " \"c\"\n" "GET /shells/TQ\n" READ "\n", 60) == 0);
  connEnd();
}



//
// A server that takes numbers and booleans as strings only: found out once
//
COR_TEST(aServerOfStrings)
{
  channelStart(SUBMODEL(PROP("P", "xs:int", "1")), BridgeDirectionBoth, HOUR);
  serverForget();
  serverRaw("HTTP/1.1 500 X\r\nContent-Length: 0\r\n\r\n");
  serverRaw("HTTP/1.1 500 X\r\nContent-Length: 2\r\n\r\nno");        // not in this form either: read back
  COR_CHECK_INT(aasPublish(connP, "M#P", "421"), BRIDGE_OK);
  COR_CHECK(serverAwait(READ, 1, 2000));
  COR_CHECK_STR(serverAsked(), "PATCH " ELEMENT("P/$value") " 421\nPATCH " ELEMENT("P/$value") " \"421\"\nGET /shells/TQ\n" READ "\n");

  serverForget();
  serverRaw("HTTP/1.1 403 X\r\nContent-Length: 0\r\n\r\n");          // who we are, not what we send
  COR_CHECK_INT(aasPublish(connP, "M#P", "421"), BRIDGE_OK);
  COR_CHECK(serverAwait(READ, 1, 2000));
  COR_CHECK_STR(serverAsked(), "PATCH " ELEMENT("P/$value") " 421\nGET /shells/TQ\n" READ "\n");

  serverForget();
  serverRaw("HTTP/1.1 500 X\r\nContent-Length: 0\r\n\r\n");
  serverAnswers("PATCH " ELEMENT("P/$value"), 204, "");
  COR_CHECK_INT(aasPublish(connP, "M#P", "422"), BRIDGE_OK);
  COR_CHECK_INT(aasPublish(connP, "M#P", "423"), BRIDGE_OK);
  COR_CHECK(serverAwait("423", 1, 2000));
  COR_CHECK_STR(serverAsked(), "PATCH " ELEMENT("P/$value") " 422\nPATCH " ELEMENT("P/$value") " \"422\"\nPATCH " ELEMENT("P/$value") " \"423\"\n");
  connEnd();
}



//
// A list: the element read, its items replaced, written whole
//
#define LIST(items) "{\"modelType\":\"SubmodelElementList\",\"idShort\":\"L\",\"typeValueListElement\":\"Property\",\"valueTypeListElement\":\"xs:int\"" items "}"
#define ITEM(value) "{\"modelType\":\"Property\",\"valueType\":\"xs:int\"" value "}"

//
// listPut - the element as it is, the values written: this PUT (NULL: none, and the list is read back)
//
static void listPut(int status, const char* element, const char* json, const char* put)
{
  static char line[2048];

  testBrokerForget();
  serverForget();
  serverAnswers("GET " ELEMENT("L"), status, element);
  COR_CHECK_INT(aasPublish(connP, "M#L", json), BRIDGE_OK);

  if (put != NULL)
  {
    snprintf(line, sizeof(line), "GET " ELEMENT("L") "\nPUT " ELEMENT("L") " %s\n", put);
    COR_CHECK(serverAwait("PUT", 1, 2000));
    COR_CHECK_STR(serverAsked(), line);
  }
  else
  {
    COR_CHECK(testBrokerAwait("{\"values\":[{\"id\":\"M#L\",\"value\":[1]", 2000));
    COR_CHECK(serverAwait("PUT", 1, 0) == false);
  }
}

COR_TEST(aListIsWrittenWhole)
{
  channelStart(SUBMODEL(LIST(",\"value\":[" ITEM(",\"value\":\"1\"") "]")), BridgeDirectionBoth, HOUR);
  serverAnswers("PUT " ELEMENT("L"), 204, "");

  listPut(200, LIST(",\"value\":[" ITEM(",\"value\":\"1\",\"semanticId\":{}") "]"), "[2,3]",
          LIST(",\"value\":[" ITEM(",\"value\":\"2\",\"semanticId\":{}") "," ITEM(",\"value\":\"3\",\"semanticId\":{}") "]"));
  listPut(200, LIST(",\"value\":[" ITEM("") "]"), "[2]", LIST(",\"value\":[" ITEM(",\"value\":\"2\"") "]"));
  listPut(200, LIST(",\"value\":[]"), "[2]", LIST(",\"value\":[" ITEM(",\"value\":\"2\"") "]"));
  listPut(200, LIST(""), "[2]", LIST(",\"value\":[" ITEM(",\"value\":\"2\"") "]"));                            // no items yet, no member
  listPut(200, "{\"modelType\":\"SubmodelElementList\"}", "[2]",
          "{\"modelType\":\"SubmodelElementList\",\"value\":[{\"modelType\":\"Property\",\"valueType\":\"xs:string\",\"value\":\"2\"}]}");
  listPut(200, LIST(",\"value\":[" ITEM(",\"value\":\"1\"") "]"), "[]", LIST(",\"value\":[]"));

  listPut(200, LIST(",\"value\":[\"1\"]"), "[2]", NULL);      // an item that is no element: nothing to copy
  listPut(200, LIST(",\"value\":[7]"), "[2]", NULL);
  listPut(500, "{}", "[2]", NULL);
  listPut(200, "{\"modelType\":\"Property\"}", "[2]", NULL);
  listPut(200, LIST(",\"value\":7"), "[2]", NULL);
  listPut(200, "no JSON", "[2]", NULL);
  connEnd();
}

COR_TEST(aListOfStrings)
{
  channelStart(SUBMODEL("{\"modelType\":\"SubmodelElementList\",\"idShort\":\"L\",\"typeValueListElement\":\"Property\",\"valueTypeListElement\":\"xs:string\",\"value\":[]}"), BridgeDirectionBoth, HOUR);
  serverForget();
  serverAnswers("GET " ELEMENT("L"), 200, "{\"modelType\":\"SubmodelElementList\"}");
  serverAnswers("PUT " ELEMENT("L"), 204, "");
  COR_CHECK_INT(aasPublish(connP, "M#L", "[\"a\"]"), BRIDGE_OK);
  COR_CHECK(serverAwait("{\"modelType\":\"Property\",\"valueType\":\"xs:string\",\"value\":\"a\"}", 1, 2000));

  noMemoryFrom = 1000;                                // the element to PUT
  noMemoryTo   = 8000;
  mallocMock   = noMemory;
  static char element[4000] = "{\"modelType\":\"SubmodelElementList\",\"idShort\":\"";
  int         len           = strlen(element);
  memset(&element[len], 'i', 2000);
  strcpy(&element[len + 2000], "\"}");
  serverForget();
  serverAnswers("GET " ELEMENT("L"), 200, element);
  COR_CHECK_INT(aasPublish(connP, "M#L", "[\"b\"]"), BRIDGE_OK);
  COR_CHECK(serverAwait(READ, 1, 2000));              // read back
  COR_CHECK(serverAwait("PUT", 1, 0) == false);
  mallocMock = NULL;
  connEnd();
}



COR_TEST(aWriteThatIsNotTaken)
{
  char reason[256];

  channelStart(SUBMODEL(PROP("P", "xs:int", "1") ",{\"modelType\":\"File\",\"idShort\":\"F\",\"value\":\"http://x/f\"}"), BridgeDirectionBoth, HOUR);
  serverForget();

  COR_CHECK_INT(aasPublish(connP, "M#X", "1"),       BRIDGE_NOT_FOUND);
  COR_CHECK_INT(aasPublish(connP, "M#F", "\"x\""),   BRIDGE_UNSUPPORTED);
  COR_CHECK_INT(aasPublish(connP, "M#P", "\"x\""),   BRIDGE_BAD_INPUT);
  COR_CHECK_INT(aasPublish(connP, "M#P", "{"),       BRIDGE_BAD_INPUT);

  COR_CHECK_INT(aasPayloadCheck(connP, "M#P", "P", "2", reason, sizeof(reason)),     BRIDGE_OK);
  COR_CHECK_INT(aasPayloadCheck(connP, "M#X", "X", "{}", reason, sizeof(reason)),    BRIDGE_OK);
  COR_CHECK_INT(aasPayloadCheck(connP, "M#F", "F", "\"x\"", reason, sizeof(reason)), BRIDGE_OK);
  COR_CHECK_INT(aasPayloadCheck(connP, "M#P", "P", "{", reason, sizeof(reason)),     BRIDGE_BAD_INPUT);
  COR_CHECK_STR(reason, "not JSON");

  strdupMock = noCopy;                                // without its valueType it would be a string's
  noCopyOf   = "xs:int";
  COR_CHECK_INT(aasPayloadCheck(connP, "M#P", "P", "2", reason, sizeof(reason)), BRIDGE_ERR);
  COR_CHECK_STR(reason, "out of memory");
  COR_CHECK_INT(aasPublish(connP, "M#P", "2"), BRIDGE_ERR);
  noCopyOf   = "M#P";
  COR_CHECK_INT(aasPublish(connP, "M#P", "2"), BRIDGE_ERR);
  strdupMock = NULL;

  COR_CHECK_INT(aasEndpointAdd(connP, "M", BridgeDirectionIn, HOUR), BRIDGE_OK);   // carried already: inbound only now
  COR_CHECK_INT(aasPublish(connP, "M#P", "2"), BRIDGE_NOT_FOUND);
  COR_CHECK_STR(serverAsked(), "");
  connEnd();
}



//
// A server that takes its time: what waits is limited
//
static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;

static void waitAtTheGate(const char* request)
{
  (void) request;
  pthread_mutex_lock(&gate);
  pthread_mutex_unlock(&gate);
}

static void* noCalloc(size_t n, size_t size)
{
  (void) n;
  (void) size;
  return NULL;
}

COR_TEST(theQueuesAreLimited)
{
  char op[200];

  channelStart(SUBMODEL(PROP("P", "xs:int", "1")), BridgeDirectionBoth, HOUR);
  serverForget();
  serverHook = waitAtTheGate;
  snprintf(op, sizeof(op), "aas+%s" ELEMENT("O"), serverUrl);

  pthread_mutex_lock(&gate);
  COR_CHECK_INT(aasPublish(connP, "M#P", "0"), BRIDGE_OK);
  COR_CHECK(serverAwait("PATCH", 1, 2000));           // it is not in the queue any more
  for (int ix = 0; ix < 256; ix++)
    COR_CHECK_INT(aasPublish(connP, "M#P", "2"), BRIDGE_OK);
  COR_CHECK_INT(aasPublish(connP, "M#P", "2"), BRIDGE_ERR);

  for (int ix = 0; ix < 255; ix++)                    // the invoker may have taken one, and waits in the server's backlog
    COR_CHECK_INT(aasServiceExecute(connP, op, "e", NULL), BRIDGE_OK);
  int left = 0;
  while ((left < 3) && (aasServiceExecute(connP, op, "last", "{}") == BRIDGE_OK))
    left++;
  COR_CHECK(left < 3);

  callocMock = noCalloc;
  COR_CHECK_INT(aasPublish(connP, "M#P", "2"), BRIDGE_ERR);
  COR_CHECK_INT(aasServiceExecute(connP, op, "e", NULL), BRIDGE_ERR);
  callocMock = NULL;

  testBrokerForget();
  serverHook = NULL;
  pthread_mutex_unlock(&gate);
  aasBridgeClose(connP, "the Bridge was deleted");    // those that did not run: failed, and why
  COR_CHECK(times("serviceUpdateIn b e failed - - {\"type\":\"https://uri.etsi.org/ngsi-ld/errors/InternalError\",\"title\":\"The AAS operation failed\",\"status\":502,"
                  "\"detail\":\"the Bridge was deleted\"}") > 0);
  aasBridgeClose(NULL, NULL);
  aasTargetsRelease(targetsP);
  serverEnd();
}



// -----------------------------------------------------------------------------
//
// Operations
//
#define VAR(name, more)       "{\"value\":{\"modelType\":\"Property\",\"idShort\":\"" name "\"" more "}}"
#define OPERATION(members)    "{\"modelType\":\"Operation\",\"idShort\":\"O\"" members "}"
#define SPEED                 OPERATION(",\"inputVariables\":[" VAR("speed", ",\"valueType\":\"xs:double\"") ",{}],\"inoutputVariables\":[" VAR("mode", "") "]")

static char operation[200];

//
// invoked - the execution of the Operation with this input ends so
//
static void invoked(const char* input, const char* output, const char* detail)
{
  char said[2048];

  testBrokerForget();
  COR_CHECK_INT(aasServiceExecute(connP, operation, "e1", input), BRIDGE_OK);
  COR_CHECK(testBrokerAwait("serviceUpdateIn", 3000));

  if (detail == NULL)
    snprintf(said, sizeof(said), "serviceUpdateIn b e1 completed - %s -\n", output);
  else
    snprintf(said, sizeof(said), "serviceUpdateIn b e1 failed - - {\"type\":\"https://uri.etsi.org/ngsi-ld/errors/InternalError\",\"title\":\"The AAS operation failed\","
             "\"status\":502,\"detail\":\"%s\"}\n", detail);
  COR_CHECK_STR(testBrokerSaid(), said);
}

static void operationStart(void)
{
  serverStart(false);
  connStart(serverUrl, NULL);
  snprintf(operation, sizeof(operation), "aas+%s" ELEMENT("O"), serverUrl);
  serverAnswers("GET " ELEMENT("O"), 200, SPEED);
}

COR_TEST(anOperationInvoked)
{
  operationStart();
  serverAnswers("POST " ELEMENT("O") "/invoke", 200, "{\"executionState\":\"Completed\",\"success\":true,"
                "\"outputArguments\":[" VAR("previous", ",\"valueType\":\"xs:double\",\"value\":\"212.5\"") ",{},7,"
                "{\"value\":{\"modelType\":\"SubmodelElementCollection\",\"idShort\":\"more\",\"value\":[1]}},{\"value\":{\"idShort\":\"none\"}}],"
                "\"inoutputArguments\":[" VAR("mode", ",\"value\":\"auto\"") "," VAR("previous", ",\"value\":\"twice\"") "]}");

  invoked("{\"id\":\"urn:e\",\"type\":\"T\",\"speed\":300,\"mode\":\"manual\"}", "{\"previous\":212.5,\"more\":[1],\"mode\":\"auto\"}", NULL);
  COR_CHECK_STR(serverAsked(), "GET " ELEMENT("O") "\nPOST " ELEMENT("O") "/invoke {\"inputArguments\":[" VAR("speed", ",\"valueType\":\"xs:double\",\"value\":\"300\"") "],"
                               "\"inoutputArguments\":[" VAR("mode", ",\"value\":\"manual\"") "],\"clientTimeoutDuration\":\"PT60S\"}\n");

  testBrokerAnswer = BRIDGE_ERR;                      // a warning
  invoked("{\"speed\":300,\"mode\":\"manual\"}", "{\"previous\":212.5,\"more\":[1],\"mode\":\"auto\"}", NULL);

  testBrokerForget();
  testBroker.abiVersion = 10;                         // a broker with no serviceUpdateIn
  serverForget();
  COR_CHECK_INT(aasServiceExecute(connP, operation, "e1", "{}"), BRIDGE_OK);
  COR_CHECK_INT(aasServiceExecute(connP, operation, "e2", "{}"), BRIDGE_OK);
  COR_CHECK(serverAwait("GET", 2, 2000));
  COR_CHECK_STR(testBrokerSaid(), "");
  connEnd();
}

COR_TEST(anInputThatDoesNotFit)
{
  operationStart();
  invoked("{\"speed\":300}",                              NULL, "the input has no 'mode' - an input variable of the operation");
  invoked("{\"mode\":\"a\"}",                             NULL, "the input has no 'speed' - an input variable of the operation");
  invoked("{\"speed\":\"fast\",\"mode\":\"a\"}",          NULL, "the input variable 'speed': not an xs:double - a number");
  invoked("{\"speed\":300,\"mode\":\"a\",\"ramp\":true}", NULL, "'ramp' is no input variable of the operation");
  invoked("[]",                                           NULL, "the input is no JSON object");

  serverAnswers("GET " ELEMENT("O"), 200, OPERATION(",\"inputVariables\":[{\"value\":{\"modelType\":\"File\",\"idShort\":\"f\"}}]"));
  invoked("{\"f\":1}", NULL, "the operation's variable 'f' is no Property - only Properties are taken");

  serverAnswers("GET " ELEMENT("O"), 200, SPEED);
  strdupMock = noCopy;
  noCopyOf   = "777";
  invoked("{\"speed\":7.77e2,\"mode\":\"a\"}", NULL, "out of memory");
  strdupMock = NULL;
  COR_CHECK(serverAwait("POST", 1, 0) == false);      // nothing was invoked
  connEnd();
}

//
// What a server calls the variables of an Operation may be anything
//
COR_TEST(variablesThatAreNoList)
{
  operationStart();
  serverAnswers("GET " ELEMENT("O"), 200, OPERATION(",\"inputVariables\":\"speed\",\"inoutputVariables\":7"));
  serverAnswers("POST " ELEMENT("O") "/invoke", 200, "{}");
  invoked("{\"speed\":300}", NULL, "'speed' is no input variable of the operation");
  invoked("{}", "{}", NULL);
  connEnd();
}

COR_TEST(anOperationThatFails)
{
  static const struct { int status; const char* answer; const char* why; } v[] =
  {
    { 200, "{\"success\":false,\"messages\":[{\"text\":\"the press is not running\"}]}", "the press is not running" },
    { 200, "{\"success\":false,\"messages\":[7]}",         "the operation ended unsuccessfully" },
    { 200, "{\"executionState\":\"Timeout\"}",             "the operation ended Timeout" },
    { 200, "[]",                                           "the server's answer is no OperationResult" },
    { 200, "",                                             "the server's answer is no OperationResult" },
    { 400, "no",                                           "the server answered 400: no" },
    { 500, "",                                             "the server answered 500" }
  };
  static const struct { int status; const char* answer; const char* why; } reads[] =
  {
    { 404, "{}",                          "the server has no such operation" },
    { 500, "{}",                          "the operation could not be read: 500" },
    { 200, "{\"modelType\":\"Property\"}", "the element is no Operation" },
    { 200, "[]",                          "the element is no Operation" }
  };

  operationStart();
  serverAnswers("GET " ELEMENT("O"), 200, OPERATION(""));
  for (int ix = 0; ix < (int) (sizeof(v) / sizeof(v[0])); ix++)
  {
    serverAnswers("POST " ELEMENT("O") "/invoke", v[ix].status, v[ix].answer);
    invoked(NULL, NULL, v[ix].why);
  }

  serverRaw("HTTP/1.1 200 OK\r\nContent-Length: 39\r\n\r\n" OPERATION(""));
  serverRaw("");
  invoked("{}", NULL, "the operation was not answered: no HTTP response");
  serverRaw("");
  invoked("{}", NULL, "the operation could not be read: no HTTP response");

  static char answer[4000] = "{\"outputArguments\":[{\"value\":{\"idShort\":\"o\",\"value\":\"";
  int         len          = strlen(answer);
  memset(&answer[len], 'o', 3000);
  strcpy(&answer[len + 3000], "\"}}]}");
  serverAnswers("POST " ELEMENT("O") "/invoke", 200, answer);
  noMemoryFrom = 2500;
  noMemoryTo   = 9000;
  mallocMock   = noMemory;
  invoked("{}", NULL, "out of memory");
  mallocMock   = NULL;

  for (int ix = 0; ix < 4; ix++)
  {
    serverAnswers("GET " ELEMENT("O"), reads[ix].status, reads[ix].answer);
    invoked("{}", NULL, reads[ix].why);
  }
  connEnd();
}

COR_TEST(whichUrlIsAnOperation)
{
  operationStart();
  COR_CHECK_INT(aasServiceExecute(connP, "http://x/submodels/TQ/submodel-elements/O", "e", "{}"), BRIDGE_NOT_FOUND);
  COR_CHECK_INT(aasServiceExecute(connP, "aas+http://x/submodels/TQ", "e", "{}"), BRIDGE_NOT_FOUND);
  COR_CHECK_INT(aasServiceExecute(connP, "aas+http:///submodel-elements/O", "e", "{}"), BRIDGE_NOT_FOUND);
  strdupMock = noCopy;
  noCopyOf   = "e9";
  COR_CHECK_INT(aasServiceExecute(connP, operation, "e9", "{}"), BRIDGE_ERR);
  strdupMock = NULL;
  connEnd();
}

//
// The credentials go to the Bridge's own server - its host in any case - and to no other
//
COR_TEST(anOperationsCredentials)
{
  char url[64];

  serverStart(false);
  snprintf(url, sizeof(url), "http://localhost:%d", serverPort);
  connStart(url, "Bearer x");
  serverAnswers("GET " ELEMENT("O"), 404, "{}");

  snprintf(operation, sizeof(operation), "aas+http://LocalHost:%d" ELEMENT("O"), serverPort);
  invoked("{}", NULL, "the server has no such operation");
  COR_CHECK(strstr(serverHead(), "Authorization: Bearer x\r\n") != NULL);

  snprintf(operation, sizeof(operation), "aas+http://127.0.0.1:%d" ELEMENT("O"), serverPort);
  invoked("{}", NULL, "the server has no such operation");
  COR_CHECK(strstr(serverHead(), "Authorization") == NULL);
  connEnd();
}

COR_TEST(anOperationOverTls)
{
  serverStart(true);
  connStart(serverUrl, NULL);                         // with a certificate of the plugin's own
  serverAnswers("GET " ELEMENT("O"), 404, "{}");
  snprintf(operation, sizeof(operation), "aas+%s" ELEMENT("O"), serverUrl);
  invoked("{}", NULL, "the server has no such operation");
  COR_CHECK_INT(aasServes(connP, serverUrl), 0);
  COR_CHECK_INT(aasServes(connP, "http://localhost"), -1);
  connEnd();
}



COR_TEST(whoseServerAUrlIsOn)
{
  serverStart(false);
  connStart("http://aas.acme.example/api", NULL);

  COR_CHECK_INT(aasServes(connP, "http://aas.acme.example/api/submodels/x"), 4);
  COR_CHECK_INT(aasServes(connP, "http://AAS.acme.example:80/api"),          4);
  COR_CHECK_INT(aasServes(connP, "http://aas.acme.example/apix"),            -1);
  COR_CHECK_INT(aasServes(connP, "http://aas.acme.example/"),                -1);
  COR_CHECK_INT(aasServes(connP, "http://aas.acme.example:81/api"),          -1);
  COR_CHECK_INT(aasServes(connP, "http://aas.acme.examples/api"),            -1);
  COR_CHECK_INT(aasServes(connP, "https://aas.acme.example/api"),            -1);
  COR_CHECK_INT(aasServes(connP, "ftp://aas.acme.example/api"),              -1);
  connEnd();
}



// -----------------------------------------------------------------------------
//
// The inventory
//
static char* inventory;
static char  why[300];

static int inventoryOf(const char* from)
{
  free(inventory);
  inventory = NULL;
  why[0]    = 0;
  return aasInventory(connP, from, 0, 1000, &inventory, why, sizeof(why));
}

static void inventoryFails(int status, const char* answer, const char* expected)
{
  serverAnswers("GET /shells", status, answer);
  COR_CHECK_INT(inventoryOf(NULL), BRIDGE_ERR);
  COR_CHECK_STR(why, expected);
}

COR_TEST(theInventory)
{
  static char paged[8000];

  serverStart(false);
  connStart(serverUrl, NULL);

  serverAnswers("GET /shells", 200, "{\"result\":[{\"id\":\"S\",\"idShort\":\"Press\",\"submodels\":[{\"keys\":[{\"value\":\"M\"}]},7,{\"keys\":[]}]},7,{\"idShort\":\"no id\"}],"
                "\"paging_metadata\":{\"cursor\":\"a/b\"}}");
  serverAnswers("GET /shells?cursor=a%2Fb", 200, "{\"result\":[{\"id\":\"S2\"}],\"paging_metadata\":{\"cursor\":\"\"}}");
  serverAnswers("GET /submodels", 200, "[{\"id\":\"M\",\"semanticId\":{\"keys\":[{\"value\":\"sem\"}]}},{}]");           // a server that does not page
  COR_CHECK_INT(inventoryOf(NULL), BRIDGE_OK);
  COR_CHECK_STR(inventory, "{\"shells\":[{\"id\":\"S\",\"idShort\":\"Press\",\"submodels\":[\"M\"]},{\"id\":\"S2\",\"submodels\":[]}],"
                           "\"submodels\":[{\"id\":\"M\",\"semanticId\":\"sem\"}]}");

  serverAnswers("GET /submodels/TQ", 200, SUBMODEL(PROP("P", "xs:int", "1")));
  COR_CHECK_INT(inventoryOf("M"), BRIDGE_OK);
  COR_CHECK_STR(inventory, "{\"node\":\"submodel\",\"id\":\"M\",\"children\":[{\"node\":\"property\",\"id\":\"M#P\",\"name\":\"P\",\"value\":1}]}");
  COR_CHECK_INT(inventoryOf("X"), BRIDGE_NOT_FOUND);
  COR_CHECK_STR(why, "the server has no shell and no submodel 'X'");
  serverAnswers("GET /shells/WA", 500, "");
  COR_CHECK_INT(inventoryOf("X"), BRIDGE_ERR);

  inventoryFails(500, "",             "GET /shells: 500");
  inventoryFails(200, "no JSON",      "GET /shells: 200");
  inventoryFails(200, "{}",           "GET /shells: no 'result' array");
  inventoryFails(200, "7",            "GET /shells: no 'result' array");
  serverRaw("");
  inventoryFails(200, "[]",           "GET /shells: no HTTP response");

  strcpy(paged, "{\"result\":[],\"paging_metadata\":{\"cursor\":\"");
  int len = strlen(paged);
  memset(&paged[len], '/', 1000);                     // %2F
  strcpy(&paged[len + 1000], "\"}}");
  inventoryFails(200, paged,          "GET /shells: the cursor of page 2 is too long");
  noMemoryFrom = 3001;
  noMemoryTo   = 3001;
  mallocMock   = noMemory;
  inventoryFails(200, paged,          "out of memory");

  static char id[4000] = "[{\"id\":\"";
  len = strlen(id);
  memset(&id[len], 'i', 3000);
  strcpy(&id[len + 3000], "\"}]");
  noMemoryTo = 10000;
  inventoryFails(200, id,             "out of memory");
  mallocMock = NULL;

  free(inventory);
  connEnd();
}



// -----------------------------------------------------------------------------
//
// A Bridge that cannot be opened: nothing is left of it
//
static int threadsLeft;

static int noMoreThreads(pthread_t* tidP, const pthread_attr_t* attrP, void* (*func)(void*), void* arg)
{
  return (threadsLeft-- > 0) ? __real_pthread_create(tidP, attrP, func, arg) : 11;
}

static AasConn* tryToOpen(void)
{
  AasTls    tls = { "ca", true, "cert", "key" };
  AasTarget target;

  COR_CHECK(aasTargetInit(&target, "http://x", "auth", NULL) == NULL);
  return aasBridgeOpen("name", "tag", &target, targetsP, NULL, "auth", &tls, &testBroker);
}

COR_TEST(aBridgeThatCannotBeOpened)
{
  const char* texts[] = { "name", "tag", "auth", "ca", "cert", "key" };

  pthread_createMock = noMoreThreads;
  for (int ix = 0; ix < 3; ix++)
  {
    threadsLeft = ix;
    COR_CHECK(tryToOpen() == NULL);
  }
  pthread_createMock = NULL;

  strdupMock = noCopy;                                // its credentials and its CAs are never left out in silence
  for (int ix = 0; ix < 6; ix++)
  {
    noCopyOf = texts[ix];
    COR_CHECK(tryToOpen() == NULL);
  }
  strdupMock = NULL;

  callocMock = noCalloc;
  COR_CHECK(tryToOpen() == NULL);
  callocMock = NULL;

  AasConn* cnP = tryToOpen();
  strdupMock = noCopy;
  noCopyOf   = "root";
  COR_CHECK_INT(aasEndpointAdd(cnP, "root", BridgeDirectionIn, 1000), BRIDGE_ERR);
  strdupMock = NULL;
  aasBridgeClose(cnP, NULL);
}
