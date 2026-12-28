#ifndef TEST_MOCKS_H_
#define TEST_MOCKS_H_

//
// FILE            mocks.h
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// The functions that a unit test can replace (corBase corUnitTest.h, COR_MOCK) - one line each, the makefile reads them
//
#include <pthread.h>                                  // pthread_t
#include <stdio.h>                                    // FILE
#include <stdlib.h>                                   // size_t
#include <sys/socket.h>                               // struct sockaddr
#include <time.h>                                     // time_t

#include <mosquitto.h>                                // mosquitto_*
#include <openssl/ssl.h>                              // SSL_*

#include "corBase/corUnitTest.h"                      // COR_MOCK

#include "../../src/aasBridge.h"                      // AasConn

typedef void (*MqttConnect)(struct mosquitto*, void*, int);
typedef void (*MqttMessage)(struct mosquitto*, void*, const struct mosquitto_message*);
typedef void (*MqttLog)(struct mosquitto*, void*, int, const char*);

COR_MOCK(void*, malloc, (size_t size), (size))
COR_MOCK(void*, calloc, (size_t n, size_t size), (n, size))
COR_MOCK(void*, realloc, (void* p, size_t size), (p, size))
COR_MOCK(char*, strdup, (const char* s), (s))
COR_MOCK(size_t, fread, (void* buf, size_t size, size_t n, FILE* fP), (buf, size, n, fP))
COR_MOCK(int, pthread_create, (pthread_t* tidP, const pthread_attr_t* attrP, void* (*func)(void*), void* arg), (tidP, attrP, func, arg))
COR_MOCK(time_t, time, (time_t* tP), (tP))
COR_MOCK(int, socket, (int family, int type, int protocol), (family, type, protocol))
COR_MOCK(int, connect, (int fd, const struct sockaddr* addrP, socklen_t len), (fd, addrP, len))
COR_MOCK(SSL_CTX*, SSL_CTX_new, (const SSL_METHOD* methodP), (methodP))
COR_MOCK(int, SSL_CTX_set_default_verify_paths, (SSL_CTX* ctxP), (ctxP))
COR_MOCK(SSL*, SSL_new, (SSL_CTX* ctxP), (ctxP))
COR_MOCK(int, SSL_write, (SSL* sslP, const void* buf, int len), (sslP, buf, len))
COR_MOCK(struct mosquitto*, mosquitto_new, (const char* id, bool clean, void* userData), (id, clean, userData))
COR_MOCK(int, mosquitto_username_pw_set, (struct mosquitto* mosqP, const char* user, const char* password), (mosqP, user, password))
COR_MOCK(int, mosquitto_tls_set, (struct mosquitto* mosqP, const char* caFile, const char* caPath, const char* cert, const char* key, int (*pwF)(char*, int, int, void*)), (mosqP, caFile, caPath, cert, key, pwF))
COR_MOCK(int, mosquitto_tls_insecure_set, (struct mosquitto* mosqP, bool insecure), (mosqP, insecure))
COR_MOCK(int, mosquitto_connect_async, (struct mosquitto* mosqP, const char* host, int port, int keepalive), (mosqP, host, port, keepalive))
COR_MOCK(int, mosquitto_loop_start, (struct mosquitto* mosqP), (mosqP))
COR_MOCK(int, mosquitto_subscribe, (struct mosquitto* mosqP, int* midP, const char* topic, int qos), (mosqP, midP, topic, qos))
COR_MOCK(void, mosquitto_connect_callback_set, (struct mosquitto* mosqP, MqttConnect f), (mosqP, f))
COR_MOCK(void, mosquitto_disconnect_callback_set, (struct mosquitto* mosqP, MqttConnect f), (mosqP, f))
COR_MOCK(void, mosquitto_message_callback_set, (struct mosquitto* mosqP, MqttMessage f), (mosqP, f))
COR_MOCK(void, mosquitto_log_callback_set, (struct mosquitto* mosqP, MqttLog f), (mosqP, f))
COR_MOCK(int, aasSubmodelChanged, (AasConn* cnP, const char* id), (cnP, id))

#endif  // TEST_MOCKS_H_
