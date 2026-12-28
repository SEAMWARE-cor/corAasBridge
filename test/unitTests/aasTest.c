//
// FILE            aasTest.c
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
#define _GNU_SOURCE                                   // strcasestr
#include <arpa/inet.h>                                // htonl
#include <netinet/in.h>                               // struct sockaddr_in
#include <pthread.h>                                  // pthread_*
#include <signal.h>                                   // signal, SIGPIPE
#include <stdio.h>                                    // snprintf, fopen, fprintf
#include <stdlib.h>                                   // mkstemp, atoi
#include <string.h>                                   // strlen, strstr
#include <sys/socket.h>                               // socket, bind, listen, accept, recv, send
#include <unistd.h>                                   // close, unlink, usleep

#include <openssl/evp.h>                              // EVP_*
#include <openssl/pem.h>                              // PEM_write_*
#include <openssl/ssl.h>                              // SSL_*
#include <openssl/x509.h>                             // X509_*

#include "aasTest.h"                                  // Own interface
#include "mocks.h"                                    // __real_malloc, __real_strdup

extern void bridgeRegister(BridgeDriver* driverP);

int          serverPort;
char         serverUrl[64];
char         serverPem[64];
void       (*serverHook)(const char* request) = NULL;
BridgeDriver driver;

static int              listenFd = -1;
static pthread_t        serverThread;
static SSL_CTX*         serverTls;
static pthread_mutex_t  serverMutex = PTHREAD_MUTEX_INITIALIZER;
static struct { const char* request; int status; const char* body; } answerV[64];
static int              answers;
static const char*      rawV[64];
static int              raws;
static int              rawsSent;
static char             asked[64 * 1024];
static char             lastHead[16 * 1024];



// -----------------------------------------------------------------------------
//
// certificateMake - issued to localhost by itself, in serverPem with its key
//
static void certificateMake(void)
{
  EVP_PKEY*  keyP  = EVP_RSA_gen(2048);
  X509*      certP = X509_new();
  X509_NAME* nameP = X509_get_subject_name(certP);

  ASN1_INTEGER_set(X509_get_serialNumber(certP), 1);
  X509_gmtime_adj(X509_getm_notBefore(certP), -3600);
  X509_gmtime_adj(X509_getm_notAfter(certP), 3600);
  X509_set_pubkey(certP, keyP);
  X509_NAME_add_entry_by_txt(nameP, "CN", MBSTRING_ASC, (const unsigned char*) "localhost", -1, -1, 0);
  X509_set_issuer_name(certP, nameP);
  X509_sign(certP, keyP, EVP_sha256());

  strcpy(serverPem, "/tmp/aasTestXXXXXX");

  FILE* fP = fdopen(mkstemp(serverPem), "w");

  PEM_write_X509(fP, certP);
  PEM_write_PrivateKey(fP, keyP, NULL, NULL, 0, NULL, NULL);
  fclose(fP);
  X509_free(certP);
  EVP_PKEY_free(keyP);
}



// -----------------------------------------------------------------------------
//
// serve - one connection: a request read, and answered
//
static int in(int fd, SSL* sslP, char* buf, int size)
{
  return (sslP != NULL) ? SSL_read(sslP, buf, size) : (int) recv(fd, buf, size, 0);
}

static void out(int fd, SSL* sslP, const char* buf, int len)
{
  while (len > 0)
  {
    int n = (sslP != NULL) ? SSL_write(sslP, buf, len) : (int) send(fd, buf, len, MSG_NOSIGNAL);

    if (n <= 0)
      return;
    buf += n;
    len -= n;
  }
}

static void serve(int fd, SSL* sslP)
{
  static char buf[256 * 1024];
  char        head[256];
  char        request[8 * 1024];
  int         len     = 0;
  char*       bodyP   = NULL;
  int         bodyLen = 0;

  while ((bodyP == NULL) || ((int) strlen(bodyP) < bodyLen))
  {
    int n = in(fd, sslP, &buf[len], sizeof(buf) - len - 1);

    if (n <= 0)
      return;

    len     += n;
    buf[len] = 0;

    if ((bodyP == NULL) && ((bodyP = strstr(buf, "\r\n\r\n")) != NULL))
    {
      bodyP  += 4;
      bodyLen = atoi(strcasestr(buf, "Content-Length:") + 15);
    }
  }

  snprintf(request, sizeof(request), "%.*s", (int) (strstr(buf, " HTTP/1.1") - buf), buf);

  pthread_mutex_lock(&serverMutex);
  snprintf(lastHead, sizeof(lastHead), "%.*s", (int) (bodyP - buf), buf);
  snprintf(&asked[strlen(asked)], sizeof(asked) - strlen(asked), "%s%s%s\n", request, (bodyLen > 0) ? " " : "", bodyP);

  const char* rawP   = (rawsSent < raws) ? rawV[rawsSent++] : NULL;
  void      (*hook)(const char* request) = serverHook;
  pthread_mutex_unlock(&serverMutex);

  if (hook != NULL)
    hook(request);

  if (rawP != NULL)
  {
    int  rawLen = strlen(rawP);
    char end    = (rawLen > 0) ? rawP[rawLen - 1] : 0;

    out(fd, sslP, rawP, ((end == HOLD[0]) || (end == CUT[0])) ? rawLen - 1 : rawLen);

    if (end == HOLD[0])
    {
      while (in(fd, sslP, buf, sizeof(buf)) > 0)
        ;
    }
    else if ((end != CUT[0]) && (sslP != NULL))
      SSL_shutdown(sslP);
    return;
  }

  int         status = 404;
  const char* answer = "{}";

  pthread_mutex_lock(&serverMutex);
  for (int ix = 0; ix < answers; ix++)
  {
    if (strcmp(answerV[ix].request, request) == 0)
    {
      status = answerV[ix].status;
      answer = answerV[ix].body;
    }
  }
  pthread_mutex_unlock(&serverMutex);

  snprintf(head, sizeof(head), "HTTP/1.1 %d X\r\nContent-Length: %d\r\n\r\n", status, (int) strlen(answer));
  out(fd, sslP, head, strlen(head));
  out(fd, sslP, answer, strlen(answer));
  if (sslP != NULL)
    SSL_shutdown(sslP);
}

static void* serverMain(void* arg)
{
  int fd;

  (void) arg;

  while ((fd = accept(listenFd, NULL, NULL)) >= 0)
  {
    SSL* sslP = NULL;

    if (serverTls != NULL)
    {
      sslP = SSL_new(serverTls);
      SSL_set_fd(sslP, fd);
    }

    if ((sslP == NULL) || (SSL_accept(sslP) == 1))
      serve(fd, sslP);

    SSL_free(sslP);
    close(fd);
  }

  return NULL;
}



// -----------------------------------------------------------------------------
//
// The server
//
void serverStart(bool tls)
{
  struct sockaddr_in addr = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
  socklen_t          len  = sizeof(addr);

  signal(SIGPIPE, SIG_IGN);                           // as the broker

  if (tls == true)
  {
    certificateMake();
    serverTls = SSL_CTX_new(TLS_server_method());
    SSL_CTX_use_certificate_file(serverTls, serverPem, SSL_FILETYPE_PEM);
    SSL_CTX_use_PrivateKey_file(serverTls, serverPem, SSL_FILETYPE_PEM);
  }

  listenFd = socket(AF_INET, SOCK_STREAM, 0);
  COR_CHECK_INT(bind(listenFd, (struct sockaddr*) &addr, sizeof(addr)), 0);
  COR_CHECK_INT(listen(listenFd, 16), 0);
  getsockname(listenFd, (struct sockaddr*) &addr, &len);
  serverPort = ntohs(addr.sin_port);
  snprintf(serverUrl, sizeof(serverUrl), (tls == true) ? "https://localhost:%d" : "http://127.0.0.1:%d", serverPort);
  pthread_create(&serverThread, NULL, serverMain, NULL);
}

void serverEnd(void)
{
  shutdown(listenFd, SHUT_RDWR);                      // accept fails
  pthread_join(serverThread, NULL);
  close(listenFd);

  if (serverTls != NULL)
  {
    SSL_CTX_free(serverTls);
    unlink(serverPem);
  }
}

void serverAnswers(const char* request, int status, const char* body)
{
  int ix = 0;

  pthread_mutex_lock(&serverMutex);
  while ((ix < answers) && (strcmp(answerV[ix].request, request) != 0))
    ix++;

  answerV[ix].request = request;
  answerV[ix].status  = status;
  answerV[ix].body    = body;
  if (ix == answers)
    answers++;
  pthread_mutex_unlock(&serverMutex);
}

void serverRaw(const char* raw)
{
  pthread_mutex_lock(&serverMutex);
  rawV[raws++] = raw;
  pthread_mutex_unlock(&serverMutex);
}

const char* serverAsked(void)
{
  static char copy[sizeof(asked)];

  pthread_mutex_lock(&serverMutex);
  strcpy(copy, asked);
  pthread_mutex_unlock(&serverMutex);
  return copy;
}

void serverForget(void)
{
  pthread_mutex_lock(&serverMutex);
  asked[0] = 0;
  pthread_mutex_unlock(&serverMutex);
}

const char* serverHead(void)
{
  static char copy[sizeof(lastHead)];

  pthread_mutex_lock(&serverMutex);
  strcpy(copy, lastHead);
  pthread_mutex_unlock(&serverMutex);
  return copy;
}

bool serverAwait(const char* text, int times, int timeoutMs)
{
  for (int ms = 0; ms <= timeoutMs; ms += 2)
  {
    int found = 0;

    for (const char* p = serverAsked(); (p = strstr(p, text)) != NULL; p++)
      found++;

    if (found >= times)
      return true;
    usleep(2000);
  }

  return false;
}



// -----------------------------------------------------------------------------
//
// The plugin
//
int driverStart(const char* config)
{
  char  path[] = "/tmp/aasTestXXXXXX";
  FILE* fP     = fdopen(mkstemp(path), "w");

  fprintf(fP, config, serverUrl, serverUrl, serverUrl);
  fclose(fP);

  driver            = (BridgeDriver) { 0 };
  driver.abiVersion = BRIDGE_ABI_VERSION;
  bridgeRegister(&driver);

  int r = driver.init(path, &testBroker);
  unlink(path);
  return r;
}

int assetAdd(const char* endpoint, BridgeDirection direction, const char* info)
{
  return driver.channelTypedAdd(endpoint, BridgeChannelTypeAssetChannel, BridgeChannelTopic, direction, info);
}



// -----------------------------------------------------------------------------
//
// No memory
//
const char*  noCopyOf;
size_t       noMemoryFrom;
size_t       noMemoryTo;

char* noCopy(const char* s)
{
  return (strstr(s, noCopyOf) != NULL) ? NULL : __real_strdup(s);
}

void* noMemory(size_t size)
{
  return ((size >= noMemoryFrom) && (size <= noMemoryTo)) ? NULL : __real_malloc(size);
}
