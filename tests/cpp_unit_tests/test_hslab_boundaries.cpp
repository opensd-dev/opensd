#include <catch2/catch_test_macros.hpp>

#include "opensd/hslab.h"
#include "opensd/initialize.h"

namespace opensd {

TEST_CASE("Only exterior HSLAB nodes carry boundary indices")
{
  auto slab = std::make_shared<HSlab>();
  slab->ninc = 3;
  slab->nlayers = 3;
  slab->uarea = 1.0;
  slab->uvar = slab->dvar = "conv";
  for (int i = 0; i < slab->nlayers; ++i) {
    auto layer = std::make_shared<Layer>();
    layer->layerno = i;
    layer->nnodes = 2;
    layer->thk_elem = 0.01;
    layer->thk_cros = 1.0;
    layer->darea = 1.0;
    layer->heat_input = 0.0;
    layer->hslab = slab.get();
    slab->layers.push_back(layer);
  }
  model::hslabs.push_back(slab);
  discretize_layers();
  model::hslabs.pop_back();

  REQUIRE(slab->uwnodes.size() == slab->ninc);
  REQUIRE(slab->dwnodes.size() == slab->ninc);
  for (const auto& layer : slab->layers) {
    for (const auto& node : layer->snodes) {
      const int j = node->node_ind % slab->ninc;
      CHECK(node->u_boundary_index == (node->wface ? -1 : j));
      CHECK(node->d_boundary_index == (node->eface ? -1 : j));
    }
  }
}

} // namespace opensd
