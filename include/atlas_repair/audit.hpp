#pragma once
#include "atlas_repair/types.hpp"

namespace atlas_repair {
// Exact defect census of a triangle soup. The result does not depend on `threads`.
AuditOutput audit_soup(const Soup& soup, int threads = 1);
} // namespace atlas_repair
