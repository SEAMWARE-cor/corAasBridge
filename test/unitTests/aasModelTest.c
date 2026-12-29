//
// FILE            aasModelTest.c
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// A shell and its submodels as the node tree (README, "AssetChannels"), and a value from and to the AAS JSON
//
// The ids of the test's models are one letter, their base64url known: S Uw, M TQ, N Tg
//
#include <stdio.h>                                    // snprintf
#include <stdlib.h>                                   // free
#include <string.h>                                   // memset, strcmp, strstr

#include "corAlloc/CorAlloc.h"                        // CorAlloc
#include "corAlloc/corAllocBufferInit.h"              // corAllocBufferInit
#include "corAlloc/corAllocBufferReset.h"             // corAllocBufferReset

#include "../../src/aasModel.h"                       // aasModelRead, aasValue*
#include "mocks.h"                                    // *Mock
#include "aasTest.h"                                  // server*

#define LEN(v) ((int) (sizeof(v) / sizeof(v[0])))



static CorAlloc ka;

static void kaStart(void)
{
  corAllocBufferInit(&ka, NULL, 0, 64 * 1024, NULL, "aas test");
}

static CorNode* parsed(const char* json)
{
  CorNode* nodeP = aasParse(&ka, json);

  COR_CHECK(nodeP != NULL);
  return nodeP;
}

//
// same - a malloc'd text is this one, and freed
//
static void same(char* text, const char* expected)
{
  COR_CHECK_STR(text, expected);
  free(text);
}



COR_TEST(idsAndPathsInAUrl)
{
  same(aasBase64Url(""), "");                         // RFC 4648, 10 - without the padding
  same(aasBase64Url("f"), "Zg");
  same(aasBase64Url("fo"), "Zm8");
  same(aasBase64Url("foo"), "Zm9v");
  same(aasBase64Url("foob"), "Zm9vYg");
  same(aasBase64Url("\xfb\xff"), "-_8");              // the two characters that are not base64's
  same(aasPathEncode("A_1~-.B[1].\xc3\xb6 /"), "A_1~-.B%5B1%5D.%C3%B6%20%2F");

  mallocMock   = noMemory;
  noMemoryFrom = 1;
  noMemoryTo   = 100;
  COR_CHECK(aasBase64Url("f") == NULL);
  COR_CHECK(aasPathEncode("f") == NULL);
}



//
// AAS JSON -> JSON, by valueType: a value is a string there, whatever it is
//
COR_TEST(aValueByItsType)
{
  static const struct { const char* valueType; const char* text; const char* json; } v[] =
  {
    { "xs:int",          "421",    "421"    }, { "xs:byte",  "-128",  "-128" }, { "xs:long", "9223372036854775807", "9223372036854775807" },
    { "xs:unsignedLong", "18446744073709551615", "\"18446744073709551615\"" }, { "xs:int", "4.5", "\"4.5\"" }, { "xs:int", "", "\"\"" },
    { "xs:double",       "212.5",  "212.5"  }, { "xs:double", "212.0", "212" }, { "xs:float", "1e3", "1000" }, { "xs:decimal", "-0.25", "-0.25" },
    { "xs:double",       "INF",    "\"INF\"" }, { "xs:double", "NaN", "\"NaN\"" }, { "xs:double", "x", "\"x\"" }, { "xs:double", "", "\"\"" },
    { "xs:boolean",      "true",   "true"   }, { "xs:boolean", "1", "true" }, { "xs:boolean", "false", "false" }, { "xs:boolean", "0", "false" },
    { "xs:boolean",      "yes",    "\"yes\"" }, { "xs:string", "1", "\"1\"" }, { "xs:date", "2026-12-28", "\"2026-12-28\"" }, { NULL, "1", "\"1\"" }
  };

  kaStart();
  for (int ix = 0; ix < LEN(v); ix++)
    same(aasRender(aasTypedValue(&ka, NULL, v[ix].valueType, v[ix].text)), v[ix].json);
  corAllocBufferReset(&ka, false);
}



COR_TEST(aValueAsText)
{
  static const struct { const char* json; const char* text; } v[] =
  {
    { "\"a\"", "a" }, { "true", "true" }, { "false", "false" }, { "-7", "-7" },
    { "0.1", "0.1" }, { "212.5", "212.5" }, { "1e300", "1e+300" }, { "0.30000000000000004", "0.30000000000000004" }, { "[]", NULL }, { "null", NULL }
  };

  kaStart();
  for (int ix = 0; ix < LEN(v); ix++)
    same(aasValueText(parsed(v[ix].json)), v[ix].text);
  corAllocBufferReset(&ka, false);
}



COR_TEST(doesAValueFit)
{
  static const struct { AasLeafKind kind; const char* valueType; const char* json; const char* why; } v[] =
  {
    { AasLeafProperty, "xs:int",             "2147483647",  NULL },
    { AasLeafProperty, "xs:int",             "2147483648",  "not an xs:int" },
    { AasLeafProperty, "xs:int",             "1.5",         "not an xs:int" },
    { AasLeafProperty, "xs:unsignedByte",    "-1",          "not an xs:unsignedByte" },
    { AasLeafProperty, "xs:positiveInteger", "0",           "not an xs:positiveInteger" },
    { AasLeafProperty, "xs:double",          "1",           NULL },
    { AasLeafProperty, "xs:double",          "1.5",         NULL },
    { AasLeafProperty, "xs:double",          "\"1.5\"",     "not an xs:double - a number" },
    { AasLeafProperty, "xs:boolean",         "true",        NULL },
    { AasLeafProperty, "xs:boolean",         "1",           "not an xs:boolean - true or false" },
    { AasLeafProperty, "xs:date",            "\"2026-12-28\"", NULL },
    { AasLeafProperty, "xs:date",            "2026",        "not an xs:date - a string" },
    { AasLeafProperty, NULL,                 "{}",          "not an xs:string - a string" },
    { AasLeafLanguage, NULL,                 "{\"en\":\"a\",\"de\":\"b\"}", NULL },
    { AasLeafLanguage, NULL,                 "{}",          "not a language map - { \"<language>\": \"<text>\" }" },
    { AasLeafLanguage, NULL,                 "\"a\"",       "not a language map - { \"<language>\": \"<text>\" }" },
    { AasLeafLanguage, NULL,                 "{\"en\":1}",  "not a language map - each member a language, its text a string" },
    { AasLeafRange,    "xs:int",             "{\"min\":1,\"max\":2}", NULL },
    { AasLeafRange,    "xs:int",             "[1,2]",       "not a range - { \"min\", \"max\" }" },
    { AasLeafRange,    "xs:int",             "{\"mid\":1}", "not a range - 'mid' is neither min nor max" },
    { AasLeafRange,    "xs:int",             "{\"min\":\"1\"}", "not an xs:int" },
    { AasLeafList,     "xs:int",             "[1,2]",       NULL },
    { AasLeafList,     "xs:int",             "1",           "not a list - an array of xs:int" },
    { AasLeafList,     NULL,                 "1",           "not a list - an array of values" },
    { AasLeafList,     "xs:int",             "[1,\"2\"]",   "not an xs:int" },
    { AasLeafReadOnly, NULL,                 "\"a\"",       "the element is not written back (a File, a Blob, the shell's assetInformation)" }
  };
  char why[256];

  kaStart();
  for (int ix = 0; ix < LEN(v); ix++)
    COR_CHECK_STR(aasValueCheck(v[ix].kind, v[ix].valueType, parsed(v[ix].json), why, sizeof(why)), v[ix].why);
  corAllocBufferReset(&ka, false);
}



//
// A write: the ValueOnly form (IDTA-01001), the same with numbers and booleans as strings (NULL: there are none), and the value
// as the next read has it
//
COR_TEST(whatAWriteSends)
{
  static const struct { AasLeafKind kind; const char* valueType; const char* json; const char* valueOnly; const char* asText; const char* asRead; } v[] =
  {
    { AasLeafProperty, "xs:double", "300.0", "300",      "\"300\"",  "300" },
    { AasLeafProperty, "xs:double", "0.1",   "0.1",      "\"0.1\"",  "0.1" },
    { AasLeafProperty, "xs:boolean", "true", "true",     "\"true\"", "true" },
    { AasLeafProperty, "xs:string", "\"m\"", "\"m\"",    NULL,       "\"m\"" },
    { AasLeafRange,    "xs:int", "{\"min\":10,\"max\":350}", "{\"min\":10,\"max\":350}", "{\"min\":\"10\",\"max\":\"350\"}", "{\"min\":10,\"max\":350}" },
    { AasLeafList,     "xs:int", "[1,2]", "[1,2]", "[\"1\",\"2\"]", "[1,2]" },
    { AasLeafList,     "xs:string", "[\"a\"]", "[\"a\"]", NULL, "[\"a\"]" },
    { AasLeafLanguage, NULL, "{\"en\":\"ACME\",\"de\":\"ACME DE\"}", "[{\"en\":\"ACME\"},{\"de\":\"ACME DE\"}]", NULL, "{\"en\":\"ACME\",\"de\":\"ACME DE\"}" }
  };

  kaStart();
  for (int ix = 0; ix < LEN(v); ix++)
  {
    CorNode* valueP = parsed(v[ix].json);

    same(aasValueOnly(&ka, v[ix].kind, valueP), v[ix].valueOnly);
    same(aasValueOnlyText(&ka, v[ix].kind, valueP), v[ix].asText);
    same(aasValueAsRead(&ka, v[ix].kind, v[ix].valueType, valueP), v[ix].asRead);
  }

  strdupMock = noCopy;                                // a value's text
  noCopyOf   = "7";
  COR_CHECK(aasValueOnlyText(&ka, AasLeafList, parsed("[7]")) == NULL);
  COR_CHECK(aasValueAsRead(&ka, AasLeafList, "xs:int", parsed("[7]")) == NULL);
  COR_CHECK(aasValueAsRead(&ka, AasLeafProperty, "xs:int", parsed("7")) == NULL);
  corAllocBufferReset(&ka, false);
}



//
// The model
//
#define KEYS(type1, value1)         "{\"type\":\"ModelReference\",\"keys\":[{\"type\":\"" type1 "\",\"value\":\"" value1 "\"}]}"
#define SHELL(submodels)            "{\"id\":\"S\",\"idShort\":\"Press\",\"submodels\":[" submodels "]}"
#define SUBMODEL(id, elements)      "{\"id\":\"" id "\",\"idShort\":\"Sm" id "\",\"submodelElements\":[" elements "]}"
#define PROP(name, type, value)     "{\"modelType\":\"Property\",\"idShort\":\"" name "\",\"valueType\":\"" type "\",\"value\":\"" value "\"}"
#define SM(id, rest)                "{\"node\":\"submodel\",\"id\":\"" id "\",\"name\":\"Sm" id "\",\"typeName\":\"Sm" id "\"," rest "}"
#define LEAF(path, name, rest)      "{\"node\":\"property\",\"id\":\"M#" path "\",\"name\":\"" name "\"," rest "}"

static AasTarget   server;
static AasTargets* targetsP;
static AasRead     read;
static char        why[512];

static void modelStart(void)
{
  AasTls tls = { NULL, false, NULL, NULL };

  serverStart(false);
  COR_CHECK(aasTargetInit(&server, serverUrl, NULL, NULL) == NULL);
  targetsP = aasTargetsCreate();
  COR_CHECK_INT(aasTargetsHome(targetsP, &server, &tls), true);
}

static void modelEnd(void)
{
  aasTargetsRelease(targetsP);
  serverEnd();
}

static int modelRead(const char* id)
{
  kaStart();
  return aasModelRead(&server, NULL, targetsP, &ka, id, &read, why, sizeof(why));
}

static void readEnd(void)
{
  aasReadRelease(&read);
  corAllocBufferReset(&ka, false);
}

//
// elements - submodel M with these elements is this node tree ("children", and what else the submodel's node has)
//
static void elements(const char* submodel, const char* expected)
{
  static char all[16 * 1024];

  serverAnswers("GET /submodels/TQ", 200, submodel);
  COR_CHECK_INT(modelRead("M"), 200);
  snprintf(all, sizeof(all), "{\"model\":%s}", expected);
  same(aasRender(read.sampleP), all);
  readEnd();
}



COR_TEST(aShellAndItsSubmodels)
{
  modelStart();
  serverAnswers("GET /shells/Uw", 200, "{\"id\":\"S\",\"idShort\":\"Press\",\"semanticId\":" KEYS("GlobalReference", "sem") ","
                "\"assetInformation\":{\"assetKind\":\"Instance\",\"globalAssetId\":\"urn:press\"},"
                "\"submodels\":[" KEYS("Submodel", "M") ",{},7," KEYS("Submodel", "N") "," KEYS("Submodel", "X") "]}");
  serverAnswers("GET /submodels/TQ", 200, SUBMODEL("M", PROP("P", "xs:int", "1")));
  serverAnswers("GET /submodels/Tg", 200, "{\"idShort\":\"a submodel with no id\"}");

  COR_CHECK_INT(modelRead("S"), 200);
  same(aasRender(read.sampleP), "{\"model\":{\"node\":\"shell\",\"id\":\"S\",\"name\":\"Press\",\"semanticIds\":[\"sem\"],\"children\":["
       "{\"node\":\"property\",\"id\":\"S#globalAssetId\",\"name\":\"globalAssetId\",\"value\":\"urn:press\"},"
       "{\"node\":\"property\",\"id\":\"S#assetKind\",\"name\":\"assetKind\",\"value\":\"Instance\"},"
       SM("M", "\"children\":[" LEAF("P", "P", "\"value\":1") "]") "]}}");

  COR_CHECK_INT(read.leaves, 3);
  COR_CHECK_INT(read.leafV[0].kind, AasLeafReadOnly);
  COR_CHECK_STR(read.leafV[2].id, "M#P");
  COR_CHECK_STR(read.leafV[2].submodelId, "M");
  COR_CHECK_STR(read.leafV[2].path, "P");
  COR_CHECK_STR(read.leafV[2].valueType, "xs:int");
  COR_CHECK_INT(read.leafV[2].kind, AasLeafProperty);
  COR_CHECK_STR(serverAsked(), "GET /shells/Uw\nGET /submodels/TQ\nGET /submodels/Tg\nGET /submodels/WA\n");   // X's is not there: no part of the model
  readEnd();
  modelEnd();
}



COR_TEST(everyElement)
{
  modelStart();

  elements(SUBMODEL("M", "{\"modelType\":\"Property\",\"idShort\":\"NoValue\"},{\"idShort\":\"NoType\"},{\"modelType\":\"Property\",\"value\":\"no idShort\"},7,"
                         "{\"modelType\":\"Capability\",\"idShort\":\"C\"},"
                         "{\"modelType\":\"Property\",\"idShort\":\"T\",\"valueType\":\"xs:double\",\"value\":\"21.5\",\"semanticId\":{\"keys\":[{\"value\":\"s1\"},{\"value\":\"s2\"}]}}"),
           SM("M", "\"children\":[" LEAF("T", "T", "\"semanticIds\":[\"s1\"],\"value\":21.5") "]"));

  elements(SUBMODEL("M", "{\"modelType\":\"MultiLanguageProperty\",\"idShort\":\"L\",\"value\":[{\"language\":\"en\",\"text\":\"a\"},{\"language\":\"de\"},{\"language\":\"es\",\"text\":\"b\"}]},"
                         "{\"modelType\":\"MultiLanguageProperty\",\"idShort\":\"None\"}"),
           SM("M", "\"children\":[" LEAF("L", "L", "\"value\":{\"en\":\"a\",\"es\":\"b\"},\"attributeType\":\"LanguageProperty\"") "]"));

  elements(SUBMODEL("M", "{\"modelType\":\"Range\",\"idShort\":\"R\",\"valueType\":\"xs:int\",\"min\":\"1\",\"max\":\"9\"},"
                         "{\"modelType\":\"Range\",\"idShort\":\"Min\",\"valueType\":\"xs:int\",\"min\":\"1\"},"
                         "{\"modelType\":\"Range\",\"idShort\":\"Neither\",\"valueType\":\"xs:int\"}"),
           SM("M", "\"children\":[" LEAF("R", "R", "\"value\":{\"min\":1,\"max\":9}") "," LEAF("Min", "Min", "\"value\":{\"min\":1}") "]"));

  elements(SUBMODEL("M", "{\"modelType\":\"SubmodelElementCollection\",\"idShort\":\"A\",\"value\":[{\"modelType\":\"SubmodelElementCollection\",\"idShort\":\"B\",\"value\":[" PROP("P", "xs:int", "1") "]}]}"),
           SM("M", "\"children\":[{\"node\":\"collection\",\"id\":\"M#A\",\"name\":\"A\",\"children\":[{\"node\":\"collection\",\"id\":\"M#A.B\",\"name\":\"B\",\"children\":["
                   LEAF("A.B.P", "P", "\"value\":1") "]}]}]"));

  elements(SUBMODEL("M", "{\"modelType\":\"File\",\"idShort\":\"F\",\"contentType\":\"image/png\",\"value\":\"https://acme.example/f.png\"},{\"modelType\":\"File\",\"idShort\":\"None\"}"),
           SM("M", "\"children\":[" LEAF("F", "F", "\"value\":\"https://acme.example/f.png\",\"contentType\":\"image/png\"") "]"));

  char expected[1024];
  snprintf(expected, sizeof(expected), SM("M", "\"children\":[" LEAF("F", "F", "\"value\":\"%s/submodels/TQ/submodel-elements/F/attachment\"") ","
                                                                LEAF("B", "B", "\"value\":\"%s/submodels/TQ/submodel-elements/B/attachment\"") ","
           "{\"node\":\"operation\",\"id\":\"M#O\",\"name\":\"O\",\"endpoint\":\"aas+%s/submodels/TQ/submodel-elements/O\","
           "\"input\":[{\"name\":\"i\",\"valueType\":\"xs:int\"},{\"name\":\"io\"}],\"output\":[{\"name\":\"io\"}]}]"), serverUrl, serverUrl, serverUrl);
  elements(SUBMODEL("M", "{\"modelType\":\"File\",\"idShort\":\"F\",\"value\":\"/aasx/f.png\"},{\"modelType\":\"Blob\",\"idShort\":\"B\"},"
                         "{\"modelType\":\"Operation\",\"idShort\":\"O\",\"inputVariables\":[{\"value\":" PROP("i", "xs:int", "") "},{},{\"value\":{}}],"
                         "\"inoutputVariables\":[{\"value\":{\"idShort\":\"io\"}}]}"), expected);

  modelEnd();
}



#define LIST(name, type, more, items) "{\"modelType\":\"SubmodelElementList\",\"idShort\":\"" name "\",\"typeValueListElement\":\"" type "\"" more ",\"value\":[" items "]}"
#define ITEM(type, value)             "{\"modelType\":\"Property\",\"valueType\":\"" type "\",\"value\":\"" value "\"}"
#define REF(value)                    "{\"modelType\":\"ReferenceElement\",\"value\":" value "}"

COR_TEST(everyList)
{
  modelStart();

  elements(SUBMODEL("M", LIST("L", "Property", ",\"valueTypeListElement\":\"xs:int\"", ITEM("xs:int", "1") ",{\"modelType\":\"Property\"}," ITEM("xs:int", "2"))),
           SM("M", "\"children\":[" LEAF("L", "L", "\"value\":[1,2],\"attributeType\":\"ListProperty\"") "]"));

  elements(SUBMODEL("M", LIST("L", "DataElement", "", ITEM("xs:int", "1") "," ITEM("xs:int", "2"))),               // of any element, but all of one valueType
           SM("M", "\"children\":[" LEAF("L", "L", "\"value\":[1,2],\"attributeType\":\"ListProperty\"") "]"));

  elements(SUBMODEL("M", LIST("L", "SubmodelElement", "", ITEM("xs:int", "1") "," ITEM("xs:string", "2"))),        // of two: a collection
           SM("M", "\"children\":[{\"node\":\"collection\",\"id\":\"M#L\",\"name\":\"L\",\"children\":["
                   LEAF("L[0]", "0", "\"value\":1") "," LEAF("L[1]", "1", "\"value\":\"2\"") "]}]"));

  elements(SUBMODEL("M", LIST("L", "SubmodelElement", "", "{\"modelType\":\"Range\",\"idShort\":\"own\",\"valueType\":\"xs:int\",\"min\":\"1\"},7")),
           SM("M", "\"children\":[{\"node\":\"collection\",\"id\":\"M#L\",\"name\":\"L\",\"children\":[" LEAF("L[0]", "own", "\"value\":{\"min\":1}") "]}]"));

  elements(SUBMODEL("M", LIST("L", "SubmodelElement", "", "")),
           SM("M", "\"children\":[{\"node\":\"collection\",\"id\":\"M#L\",\"name\":\"L\",\"children\":[]}]"));

  elements(SUBMODEL("M", LIST("L", "ReferenceElement", "", REF(KEYS("Submodel", "N")) "," REF("{\"keys\":[]}") "," REF("{\"keys\":[{}]}") "," REF(KEYS("GlobalReference", "urn:x")))),
           SM("M", "\"children\":[],\"references\":[{\"type\":\"L\",\"target\":\"N\"},{\"type\":\"L\",\"target\":\"urn:x\"}]"));

  modelEnd();
}



//
// A reference to an element: its keys down to it, a list's item by its index
//
#define DEEP "{\"keys\":[{\"type\":\"Submodel\",\"value\":\"M\"},{\"type\":\"SubmodelElementCollection\",\"value\":\"A\"},{\"type\":\"SubmodelElementList\",\"value\":\"B\"}," \
             "{\"type\":\"Property\",\"value\":\"3\"},{\"type\":\"Property\"}]}"

COR_TEST(referencesAndRelationships)
{
  modelStart();

  elements(SUBMODEL("M", "{\"modelType\":\"ReferenceElement\",\"idShort\":\"To\",\"value\":" DEEP "},"
                         "{\"modelType\":\"ReferenceElement\",\"idShort\":\"Nowhere\"},"
                         "{\"modelType\":\"RelationshipElement\",\"idShort\":\"Rel\",\"first\":{\"keys\":[{\"type\":\"Submodel\",\"value\":\"M\"},{\"type\":\"Property\",\"value\":\"P\"}]},\"second\":" KEYS("Submodel", "N") "},"
                         "{\"modelType\":\"RelationshipElement\",\"idShort\":\"Half\",\"first\":" KEYS("Submodel", "M") "},"
                         "{\"modelType\":\"RelationshipElement\",\"idShort\":\"Elsewhere\",\"first\":" KEYS("Submodel", "X") ",\"second\":" KEYS("Submodel", "N") "},"
                         PROP("P", "xs:int", "1")),
           SM("M", "\"children\":[" LEAF("P", "P", "\"value\":1,\"references\":[{\"type\":\"Rel\",\"target\":\"N\"}]") "],"
                   "\"references\":[{\"type\":\"To\",\"target\":\"M#A.B[3]\"}]"));

  modelEnd();
}



//
// fails - the read of S fails with this status, and why
//
static void fails(int status, const char* expected)
{
  COR_CHECK_INT(modelRead("S"), status);
  COR_CHECK_STR(why, expected);
  COR_CHECK(read.leafV == NULL);
  readEnd();
}

COR_TEST(aModelThatCannotBeRead)
{
  modelStart();

  fails(404, "the server has no shell and no submodel 'S'");
  serverAnswers("GET /submodels/Uw", 200, "{\"idShort\":\"x\"}");
  fails(502, "the submodel has no id");
  serverAnswers("GET /submodels/Uw", 503, "");
  fails(503, "GET /submodels/Uw: 503");
  serverAnswers("GET /shells/Uw", 500, "{}");
  fails(500, "GET /shells/Uw: 500");
  serverAnswers("GET /shells/Uw", 200, "no JSON");
  fails(502, "GET /shells/Uw: the answer is no JSON object");
  serverAnswers("GET /shells/Uw", 200, "");
  fails(502, "GET /shells/Uw: the answer is no JSON object");
  serverAnswers("GET /shells/Uw", 200, "[]");
  fails(502, "GET /shells/Uw: the answer is no JSON object");
  serverAnswers("GET /shells/Uw", 200, "{\"idShort\":\"x\"}");
  fails(502, "the shell has no id");
  serverRaw("");
  fails(0, "GET /shells/Uw: no HTTP response");
  serverAnswers("GET /shells/Uw", 200, SHELL(KEYS("Submodel", "M")));
  serverAnswers("GET /submodels/TQ", 500, "{}");
  fails(500, "GET /submodels/TQ: 500");               // not a model with a submodel fewer

  modelEnd();
}



//
// A registry (IDTA-01002): the shell and its submodels where their descriptors say
//
#define ENDPOINT(iface, href) "{\"interface\":\"" iface "\",\"protocolInformation\":{\"href\":\"" href "\"}}"

static int registryRead(void)
{
  kaStart();
  return aasModelRead(&server, &server, targetsP, &ka, "S", &read, why, sizeof(why));
}

static void registryFails(const char* descriptor, int status, const char* expected)
{
  serverAnswers("GET /shell-descriptors/Uw", status, descriptor);
  COR_CHECK(registryRead() != 200);
  COR_CHECK_STR(why, expected);
  readEnd();
}

COR_TEST(whereARegistrySays)
{
  static char descriptor[2048];
  static char longHref[2300];
  char        format[] = "{\"endpoints\":[{}," ENDPOINT("OTHER", "http://nowhere.invalid") "," ENDPOINT("AAS-3.0", "%s/a//shells/Uw") "],"
                         "\"submodelDescriptors\":[{\"id\":\"X\"},{\"id\":\"M\",\"endpoints\":[" ENDPOINT("x", "%s/b/") "," ENDPOINT("y", "http://nowhere.invalid") "]},"
                         "{\"id\":\"N\",\"endpoints\":[" ENDPOINT("SUBMODEL-3.0", "%s") "]}]}";

  modelStart();
  snprintf(descriptor, sizeof(descriptor), format, serverUrl, serverUrl, "ftp://x");
  serverAnswers("GET /shell-descriptors/Uw", 200, descriptor);
  serverAnswers("GET /a/shells/Uw", 200, SHELL(KEYS("Submodel", "M") "," KEYS("Submodel", "O")));
  serverAnswers("GET /b/submodels/TQ", 200, SUBMODEL("M", PROP("P", "xs:int", "1")));
  serverAnswers("GET /a/submodels/Tw", 200, SUBMODEL("O", ""));                        // not among the descriptors: the shell's server
  COR_CHECK_INT(registryRead(), 200);
  COR_CHECK_STR(serverAsked(), "GET /shell-descriptors/Uw\nGET /a/shells/Uw\nGET /b/submodels/TQ\nGET /a/submodels/Tw\n");
  COR_CHECK_STR(read.leafV[0].serverP->basePath, "/b");                                // where it is written, too
  readEnd();

  serverAnswers("GET /a/shells/Uw", 200, SHELL(KEYS("Submodel", "N")));
  COR_CHECK_INT(registryRead(), 502);
  COR_CHECK_STR(why, "the registry's href: ftp://x: url is http[s]://<host>[:<port>][/<base path>]");
  readEnd();

  registryFails("{}", 200, "the registry's descriptor of 'S' has no endpoint");
  registryFails("{\"endpoints\":[" ENDPOINT("AAS-3.0", "aas") "]}", 200, "the registry's href: aas: url is http[s]://<host>[:<port>][/<base path>]");
  registryFails("{}", 500, "the registry: GET /shell-descriptors/Uw: 500");

  strcpy(longHref, "{\"endpoints\":[{\"protocolInformation\":{\"href\":\"");
  int len = strlen(longHref);
  memset(&longHref[len], 'h', 2100);
  strcpy(&longHref[len + 2100], "\"}}]}");
  serverAnswers("GET /shell-descriptors/Uw", 200, longHref);
  COR_CHECK_INT(registryRead(), 502);
  COR_CHECK(strncmp(why, "the registry's href is too long: hhh", 36) == 0);
  readEnd();

  serverAnswers("GET /shell-descriptors/Uw", 404, "{}");                                 // it does not know it: the server
  serverAnswers("GET /shells/Uw", 200, SHELL(""));
  COR_CHECK_INT(registryRead(), 200);
  readEnd();
  modelEnd();
}



//
// A structure longer than the skeleton's first buffer, and an idShortPath longer than any: nothing is cut
//
COR_TEST(nothingIsCut)
{
  static char submodel[40 * 1024];
  static char name[20001];
  static char id[20100];

  modelStart();
  memset(name, 'n', 20000);
  snprintf(submodel, sizeof(submodel), "{\"id\":\"M\",\"submodelElements\":[{\"modelType\":\"SubmodelElementCollection\",\"idShort\":\"%s\",\"value\":["
           PROP("P1", "xs:int", "1") "," PROP("P2", "xs:int", "2") "]}]}", name);
  serverAnswers("GET /submodels/TQ", 200, submodel);
  COR_CHECK_INT(modelRead("M"), 200);
  COR_CHECK_INT(read.leaves, 2);
  snprintf(id, sizeof(id), "M#%s.P2", name);
  COR_CHECK_STR(read.leafV[1].id, id);
  COR_CHECK(strstr(read.skeleton, id) != NULL);
  readEnd();
  modelEnd();
}

//
// The structure is what a change of it is told by - a text in it with what separates its parts is another text
//
COR_TEST(aSkeletonCannotBeForged)
{
  static char first[1024];

  modelStart();
  serverAnswers("GET /submodels/TQ", 200, "{\"id\":\"M\",\"submodelElements\":[" PROP("a", "xs:int", "1") "," PROP("b", "xs:int", "1") "]}");
  COR_CHECK_INT(modelRead("M"), 200);
  snprintf(first, sizeof(first), "%s", read.skeleton);
  readEnd();

  serverAnswers("GET /submodels/TQ", 200, "{\"id\":\"M\",\"submodelElements\":["
                PROP("a\\\";}{node=\\\"node\\\":\\\"property\\\";id=\\\"id\\\":\\\"M#b\\\";name=\\\"name\\\":\\\"b", "xs:int", "1") "]}");
  COR_CHECK_INT(modelRead("M"), 200);
  COR_CHECK_INT(read.leaves, 1);
  COR_CHECK(strcmp(first, read.skeleton) != 0);
  COR_CHECK(strstr(read.skeleton, "a\\\";}{") != NULL);
  readEnd();
  modelEnd();
}



static void* noRealloc(void* p, size_t size)
{
  (void) p;
  (void) size;
  return NULL;
}

static size_t noReallocOver;

static void* noBigRealloc(void* p, size_t size)
{
  return (size > noReallocOver) ? NULL : __real_realloc(p, size);
}

COR_TEST(noMemoryForAModel)
{
  modelStart();
  serverAnswers("GET /shells/Uw", 200, SHELL(KEYS("Submodel", "M")));
  serverAnswers("GET /submodels/TQ", 200, SUBMODEL("M", PROP("Prop", "xs:int", "12345") ",{\"modelType\":\"Blob\",\"idShort\":\"Blob\"}"));

  strdupMock = noCopy;                                // a leaf's id, its type (it would be a string's), its submodel, its path
  noCopyOf   = "M#Prop";
  fails(500, "out of memory");
  noCopyOf   = "xs:int";
  fails(500, "out of memory");
  noCopyOf   = "M";
  fails(500, "out of memory");
  strdupMock = NULL;

  reallocMock   = noBigRealloc;                       // the skeleton
  noReallocOver = 4095;
  fails(500, "out of memory");
  noReallocOver = 1000;                               // the leaves: the bodies are shorter
  fails(500, "out of memory");
  reallocMock   = noRealloc;                          // the first body
  fails(0, "GET /shells/Uw: out of memory");
  reallocMock   = NULL;

  mallocMock   = noMemory;
  noMemoryFrom = 5;                                   // "S" in base64url
  noMemoryTo   = 5;
  fails(500, "out of memory");
  noMemoryFrom = 13;                                  // "Blob" percent-encoded
  noMemoryTo   = 13;
  fails(500, "out of memory");
  serverAnswers("GET /shells/Uw", 200, SHELL(KEYS("Submodel", "7 chars")));   // in base64url
  fails(500, "out of memory");

  static char submodel[4000];                         // a name in the skeleton
  char        name[3001] = "";
  memset(name, 'n', 3000);
  snprintf(submodel, sizeof(submodel), "{\"id\":\"S\",\"idShort\":\"%s\"}", name);
  serverAnswers("GET /shells/Uw", 404, "{}");
  serverAnswers("GET /submodels/Uw", 200, submodel);
  noMemoryFrom = 3000;
  noMemoryTo   = 10000;
  fails(500, "out of memory");
  mallocMock   = NULL;

  modelEnd();
}
