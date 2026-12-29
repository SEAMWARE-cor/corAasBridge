//
// FILE            aasPushTest.c
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// An AAS server's events: the MQTT client as configured, and what submodel an event is about. libmosquitto has no broker here: its
// callbacks are taken as they are set, and called
//
#include <stdio.h>                                    // snprintf
#include <string.h>                                   // memset, strlen

#include "../../src/aasPush.h"                        // aasPushStart, aasPushStop
#include "../../src/aasModel.h"                       // aasBase64Url
#include "mocks.h"                                    // mosquitto_*Mock, aasSubmodelChangedMock
#include "aasTest.h"                                  // COR_*

static MqttConnect  onConnect;
static MqttConnect  onDisconnect;
static MqttMessage  onMessage;
static MqttLog      onLog;
static void*        client;                           // the callbacks' userData
static char         said[4096];                       // what libmosquitto was asked for, a line each
static int          connectAnswer;
static int          loopAnswer;



static struct mosquitto* mqttNew(const char* id, bool clean, void* userData)
{
  client = userData;
  snprintf(&said[strlen(said)], sizeof(said) - strlen(said), "new %s %d\n", id, clean);
  return __real_mosquitto_new(id, clean, userData);
}

static int mqttUser(struct mosquitto* mosqP, const char* user, const char* password)
{
  (void) mosqP;
  snprintf(&said[strlen(said)], sizeof(said) - strlen(said), "user %s %s\n", user, (password != NULL) ? password : "-");
  return MOSQ_ERR_SUCCESS;
}

static int mqttTls(struct mosquitto* mosqP, const char* caFile, const char* caPath, const char* cert, const char* key, int (*pwF)(char*, int, int, void*))
{
  (void) mosqP;
  (void) pwF;
  snprintf(&said[strlen(said)], sizeof(said) - strlen(said), "tls %s %s %s %s\n", (caFile != NULL) ? caFile : "-", (caPath != NULL) ? caPath : "-", (cert != NULL) ? cert : "-", (key != NULL) ? key : "-");
  return MOSQ_ERR_SUCCESS;
}

static int mqttInsecure(struct mosquitto* mosqP, bool insecure)
{
  (void) mosqP;
  snprintf(&said[strlen(said)], sizeof(said) - strlen(said), "insecure %d\n", insecure);
  return MOSQ_ERR_SUCCESS;
}

static int mqttConnect(struct mosquitto* mosqP, const char* host, int port, int keepalive)
{
  (void) mosqP;
  (void) keepalive;
  snprintf(&said[strlen(said)], sizeof(said) - strlen(said), "connect %s %d\n", host, port);
  return connectAnswer;
}

static int mqttLoop(struct mosquitto* mosqP)
{
  (void) mosqP;
  return loopAnswer;
}

static int mqttSubscribe(struct mosquitto* mosqP, int* midP, const char* topic, int qos)
{
  (void) mosqP;
  (void) midP;
  snprintf(&said[strlen(said)], sizeof(said) - strlen(said), "subscribe %s %d\n", topic, qos);
  return MOSQ_ERR_SUCCESS;
}

static void connectSet(struct mosquitto* mosqP, MqttConnect f)    { (void) mosqP; onConnect    = f; }
static void disconnectSet(struct mosquitto* mosqP, MqttConnect f) { (void) mosqP; onDisconnect = f; }
static void messageSet(struct mosquitto* mosqP, MqttMessage f)    { (void) mosqP; onMessage    = f; }
static void logSet(struct mosquitto* mosqP, MqttLog f)            { (void) mosqP; onLog        = f; }

//
// changed - the submodel of an event; its thread cannot be cancelled now (aasPushStop does): the connection is locked
//
static int changed(AasConn* cnP, const char* id)
{
  int state;

  COR_CHECK(cnP == (AasConn*) said);
  pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &state);
  pthread_setcancelstate(state, NULL);
  COR_CHECK_INT(state, PTHREAD_CANCEL_DISABLE);
  snprintf(&said[strlen(said)], sizeof(said) - strlen(said), "changed %s\n", id);
  return 1;
}

static AasPush* pushStart(const AasPushConfig* configP, char* why, int whyLen)
{
  mosquitto_newMock                     = mqttNew;
  mosquitto_username_pw_setMock         = mqttUser;
  mosquitto_tls_setMock                 = mqttTls;
  mosquitto_tls_insecure_setMock        = mqttInsecure;
  mosquitto_connect_asyncMock           = mqttConnect;
  mosquitto_loop_startMock              = mqttLoop;
  mosquitto_subscribeMock               = mqttSubscribe;
  mosquitto_connect_callback_setMock    = connectSet;
  mosquitto_disconnect_callback_setMock = disconnectSet;
  mosquitto_message_callback_setMock    = messageSet;
  mosquitto_log_callback_setMock        = logSet;
  aasSubmodelChangedMock                = changed;
  said[0]                               = 0;
  return aasPushStart(configP, (AasConn*) said, "aas", why, whyLen);
}



COR_TEST(theClientAsConfigured)
{
  static const struct { AasPushConfig config; const char* said; } v[] =
  {
    { { .url = "mqtt://mqtt.acme.example",             .clientId = "c" },                                        "new c 1\nconnect mqtt.acme.example 1883\n" },
    { { .url = "mqtt://h:1884/", .username = "u", .password = "p", .clientId = "c" },                            "new c 1\nuser u p\nconnect h 1884\n" },
    { { .url = "mqtts://h/x", .clientId = "c" },                                                                 "new c 1\ntls - /etc/ssl/certs - -\nconnect h 8883\n" },
    { { .url = "mqtts://h", .caFile = "ca", .insecure = true, .clientCert = "cert", .clientId = "c" },           "new c 1\ntls ca - cert cert\ninsecure 1\nconnect h 8883\n" },
    { { .url = "mqtts://h", .clientCert = "cert", .clientKey = "key", .clientId = "c" },                         "new c 1\ntls - /etc/ssl/certs cert key\nconnect h 8883\n" }
  };
  char why[256];

  for (int ix = 0; ix < (int) (sizeof(v) / sizeof(v[0])); ix++)
  {
    AasPush* pP = pushStart(&v[ix].config, why, sizeof(why));
    COR_CHECK(pP != NULL);
    COR_CHECK_STR(said, v[ix].said);
    aasPushStop(pP);
  }

  AasPushConfig noId = { .url = "mqtt://h" };         // one of our own: some brokers refuse an empty one
  AasPush*      pP   = pushStart(&noId, why, sizeof(why));
  COR_CHECK(strncmp(said, "new coraine-aas-", 16) == 0);
  COR_CHECK_INT(strcspn(&said[16], " "), 8);
  aasPushStop(pP);
  aasPushStop(NULL);
}



static struct mosquitto* noClient(const char* id, bool clean, void* userData)
{
  (void) id;
  (void) clean;
  (void) userData;
  return NULL;
}

static int noUser(struct mosquitto* mosqP, const char* user, const char* password)
{
  (void) mosqP;
  (void) user;
  (void) password;
  return MOSQ_ERR_NOMEM;
}

static void* noCalloc(size_t n, size_t size)
{
  (void) n;
  (void) size;
  return NULL;
}

static void refused(AasPushConfig config, const char* expected)
{
  char why[400];

  COR_CHECK(aasPushStart(&config, NULL, "aas", why, sizeof(why)) == NULL);
  COR_CHECK_STR(why, expected);
}

COR_TEST(aConfigurationThatCannotBeUsed)
{
  static char longHost[300] = "mqtt://";

  refused((AasPushConfig) { .url = "http://h" }, "push.url - mqtt[s]://<host>[:<port>], the MQTT broker the AAS server publishes its events to");
  refused((AasPushConfig) { .url = "mqtt://h", .caFile = "x" }, "push.caFile, insecure, clientCert - the url is not mqtts://");
  refused((AasPushConfig) { .url = "mqtts://h", .clientKey = "x" }, "push.clientKey without push.clientCert");
  refused((AasPushConfig) { .url = "mqtt://h", .password = "x" }, "push.passwordEnv without push.usernameEnv");
  refused((AasPushConfig) { .url = "mqtt://" }, "push.url - no host");
  memset(&longHost[7], 'h', 256);
  refused((AasPushConfig) { .url = longHost }, "push.url - no host");
  refused((AasPushConfig) { .url = "mqtt://h:0" }, "push.url - the port is no number of 1-65535");
  refused((AasPushConfig) { .url = "mqtt://h:65536" }, "push.url - the port is no number of 1-65535");
  refused((AasPushConfig) { .url = "mqtt://h:18x" }, "push.url - the port is no number of 1-65535");
  refused((AasPushConfig) { .url = "mqtts://h", .caFile = "/no/such/file" },
          "push: TLS - Invalid arguments provided. (caFile, clientCert, clientKey: PEM files that can be read, the key not encrypted)");

  mosquitto_newMock = noClient;
  refused((AasPushConfig) { .url = "mqtt://h" }, "push: the MQTT client could not be made");
  mosquitto_newMock = NULL;
  mosquitto_username_pw_setMock = noUser;
  refused((AasPushConfig) { .url = "mqtt://h", .username = "u" }, "push: the username could not be set");
  mosquitto_connect_asyncMock = mqttConnect;
  mosquitto_loop_startMock    = mqttLoop;
  loopAnswer                  = MOSQ_ERR_ERRNO;
  refused((AasPushConfig) { .url = "mqtt://h" }, "push: the MQTT client's thread could not be started");
  callocMock = noCalloc;
  refused((AasPushConfig) { .url = "mqtt://h" }, "out of memory");
}



//
// event - a message: the submodel it is about ("": none)
//
static void event(const char* topic, const char* payload, const char* submodel)
{
  struct mosquitto_message message = { .topic = (char*) topic, .payload = (void*) payload, .payloadlen = strlen(payload) };
  char                     expected[2100];

  said[0] = 0;
  onMessage(NULL, client, &message);
  snprintf(expected, sizeof(expected), "changed %s\n", submodel);
  COR_CHECK_STR(said, (submodel[0] == 0) ? "" : expected);
}

#define ELEMENT "{\"element\":{\"keys\":[7,{\"type\":\"Shell\",\"value\":\"S\"},{\"type\":\"Submodel\",\"value\":\"M\"},{\"type\":\"Property\",\"value\":\"P\"}]}}"

COR_TEST(whatAnEventIsAbout)
{
  AasPushConfig config = { .url = "mqtt://h" };
  char          why[256];
  static char   longTopic[4096] = "sm-repository/r/submodels/";
  AasPush*      pP              = pushStart(&config, why, sizeof(why));

  said[0] = 0;
  onConnect(NULL, client, 0);
  COR_CHECK_STR(said, "subscribe sm-repository/+/submodels/# 0\nsubscribe events/+ 0\n");

  event("sm-repository/r/submodels/TQ/submodelElements/P/value/updated", "1", "M");                      // Eclipse BaSyx
  event("sm-repository/r/submodels/TQ/submodelElements/P/deleted", "", "M");
  event("sm-repository/r/submodels/updated", "{\"id\":\"M\",\"submodelElements\":[]}", "M");
  event("sm-repository/r/submodels/updated", "{\"id\":7,\"submodelElements\":[]}", "");
  event("sm-repository/r/submodels/updated", "{\"id\":\"M\"}", "");
  event("sm-repository/r/submodels/updated", "", "");
  event("sm-repository/r/submodels/!!/submodelElements/P/updated", "", "");
  event("sm-repository/r/shells/x", "", "");
  event("sm-repository/r", "", "");
  memset(&longTopic[26], 'a', 4000);
  strcpy(&longTopic[4026], "/x");
  event(longTopic, "", "");

  event("events/ValueChangeEventMessage", ELEMENT, "M");                                                 // FA3ST Service
  event("events/ElementCreateEventMessage", ELEMENT, "M");
  event("events/ElementUpdateEventMessage", ELEMENT, "M");
  event("events/ElementDeleteEventMessage", ELEMENT, "M");
  event("events/ElementReadEventMessage", ELEMENT, "");                                                  // no change
  event("events/ValueChangeEventMessage", "{\"element\":{\"keys\":[{\"type\":\"Shell\",\"value\":\"S\"}]}}", "");
  event("events/ValueChangeEventMessage", "no JSON", "");
  event("events/ValueChangeEventMessage", "[]", "");
  event("events/ValueChangeEventMessage", "", "");
  event("another/topic", ELEMENT, "");

  mallocMock   = noMemory;
  noMemoryFrom = sizeof(ELEMENT);
  noMemoryTo   = sizeof(ELEMENT);
  event("events/ValueChangeEventMessage", ELEMENT, "");
  mallocMock = NULL;
  aasPushStop(pP);
}



//
// The connection: refused, never there, lost, gone on purpose - all of it in the log only, and nobody is told to read
//
COR_TEST(aConnectionThatIsNotThere)
{
  AasPushConfig config = { .url = "mqtt://h", .clientId = "c" };
  char          why[256];

  connectAnswer = MOSQ_ERR_EAI;
  AasPush* pP = pushStart(&config, why, sizeof(why));  // tried again by the loop: started
  COR_CHECK(pP != NULL);
  onLog(NULL, client, MOSQ_LOG_DEBUG, "x");
  onLog(NULL, client, MOSQ_LOG_ERR, "OpenSSL Error[0]: certificate verify failed");
  onDisconnect(NULL, client, MOSQ_ERR_PROTOCOL);
  onConnect(NULL, client, 5);
  COR_CHECK_STR(said, "new c 1\nconnect h 1883\n");    // not authorised: nothing subscribed

  onConnect(NULL, client, 0);
  onDisconnect(NULL, client, 0);
  onDisconnect(NULL, client, MOSQ_ERR_CONN_LOST);
  said[0] = 0;
  onConnect(NULL, client, 0);                          // subscribed again: the session is a clean one
  COR_CHECK_STR(said, "subscribe sm-repository/+/submodels/# 0\nsubscribe events/+ 0\n");
  aasPushStop(pP);
}
