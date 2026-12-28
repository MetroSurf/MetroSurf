#pragma once

#include "LinkTimeConstant.h"
#include "NativeFunction.h"

namespace JSC {

static constexpr auto getFromConstantTableConstant = static_cast<LinkTimeConstant>(numberOfLinkTimeConstants);
static constexpr unsigned numberOfLinkTimeConstantsWithTable = numberOfLinkTimeConstants + 1;

JSC_DECLARE_HOST_FUNCTION(globalFuncGetFromConstantTable);

}
