#ifndef SkGradientTableSOS2_DEFINED
#define SkGradientTableSOS2_DEFINED

#include "src/shaders/SkShaderBase.h"

class SkArenaAlloc;
class SkGradientBaseShader;
struct SkColor4fXformer;
struct SkStageRec;

// SOS2: a gradient's colours from a table, in place of the search through its stops and the
// arithmetic that Skia's stages do for every pixel (SkGradientTableSOS2.cpp has which gradients
// and how exact). SkGradientBaseShader asks both.
namespace SkGradientTable {

// Appends the stages that take t to its colour in the destination, after the gradient's own that
// work t out: the table's, and true; or nothing, and false, where the gradient has no table and
// Skia's stages have to follow. `colors` are the gradient's, made for rec.fDstCS.
bool AppendStages(const SkGradientBaseShader&,
                  const SkStageRec& rec,
                  const SkShaders::MatrixRec&,
                  const SkColor4fXformer& colors);

// What SkGradientBaseShader::onMakeContext gives: a linear or radial gradient's table a span at
// a time, or null.
SkShaderBase::Context* MakeContext(const SkGradientBaseShader&,
                                   const SkShaderBase::ContextRec&,
                                   SkArenaAlloc*);

}  // namespace SkGradientTable

#endif
