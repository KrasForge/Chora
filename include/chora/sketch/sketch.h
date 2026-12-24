#pragma once

#include "chora/core/error.h"

#include <string>

// Turns a drawing into a document that can run: chora.sketch-v1 in, chora.sketch-reading-v1 out.
//
//   stocks   boxes are stocks ("Tank = 20"), arrows between them flows ("drain = 0.1*Tank"), ellipses
//            parameters ("k = 0.02") or formulas; an arrow that ends in the open leads outside
//   states   ellipses are states, arrows between them the share that changes state in a second
//   field    boxes are solids ("copper", "chip 5 W limit 85"), text "air 25" the surroundings, lines along
//            the border fixed temperatures ("fixed 20")
//
// The reading says for each element what it was taken for, and lists as problems whatever had to be guessed
// or does not run. Nothing is dropped in silence: the person who drew it corrects the document.
namespace chora::sketch {

std::string read(const std::string& json);

} // namespace chora::sketch
