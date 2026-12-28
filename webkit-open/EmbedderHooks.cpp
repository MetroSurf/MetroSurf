/*
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES,
 * INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND
 * FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE
 * AUTHORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY,
 * OR CONSEQUENTIAL DAMAGES ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE,
 * EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include "EmbedderHooks.h"

#include <stdlib.h>

namespace WKWP::Hooks {

WebCore::NetworkStorageSession& (*storageSession)();
String (*indexedDatabaseDirectory)();
void (*prepareIndexedDBDirectory)(const String&);
bool (*requestIndexedDBSpace)(const String&, const WebCore::ClientOrigin&, uint64_t);

}

namespace WKWP {

void setEnvironmentVariable(const char* name, const char* value)
{
    _putenv_s(name, value);
}

const char* environmentVariable(const char* name)
{
    return getenv(name);
}

#if defined(METROSURF_PGO_GEN)
extern "C" int __llvm_profile_write_file(void);
extern "C" void __llvm_profile_set_filename(const char*);

void writeExecutionProfile(const char* path)
{
    __llvm_profile_set_filename(path);
    __llvm_profile_write_file();
}
#endif

}
