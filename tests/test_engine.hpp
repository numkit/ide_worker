#pragma once
// modules/ide_worker/tests/test_engine.hpp — Test-only domain module installer for ide_worker tests.

#include <numkit/crypto.hpp>
#include <numkit/dsp.hpp>
#include <numkit/engine/engine.hpp>
#include <numkit/linalg.hpp>
#include <numkit/math.hpp>
#include <numkit/ode.hpp>
#include <numkit/optim.hpp>
#include <numkit/pkg.hpp>
#include <numkit/str.hpp>
#include <numkit/table.hpp>
#include <numkit/time.hpp>

namespace numkit::test_support {

inline void installIdeTestModules(Engine &engine)
{
    crypto::install(engine);
    str::install(engine);
    time::install(engine);
    table::install(engine);
    math::install(engine);
    linalg::install(engine);
    dsp::install(engine);
    ode::install(engine);
    optim::install(engine);
    pkg::install(engine);
}

} // namespace numkit::test_support
