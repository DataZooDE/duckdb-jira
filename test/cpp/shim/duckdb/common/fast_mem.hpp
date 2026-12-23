// Stand-in for the unit tests only. DuckDB 1.5's yyjson.hpp includes this header and uses none of its functions; the real
// one would bring in DuckDB's headers, which pure code must not see. DuckDB 2.0's yyjson.hpp does not include it.
#pragma once

// yyjson.hpp includes <stdint.h> inside its namespace: the real header had declared it globally before that.
#include <stdint.h>
