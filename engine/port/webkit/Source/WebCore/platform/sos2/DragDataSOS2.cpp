#include "config.h"
#include "DragData.h"

namespace WebCore {
// WebCore's native selection/autoscroll path is enabled, but the embedding's
// EmptyDragClient advertises no system drag sources. No external file, URL or
// clipboard payload may enter a renderer through this unimplemented transport.
bool DragData::containsURL(FilenameConversionPolicy) const { return false; }

bool DragData::containsPlainText() const { return false; }

bool DragData::containsCompatibleContent(DraggingPurpose) const { return false; }

String DragData::asURL(FilenameConversionPolicy, String *title) const {
    if (title) *title = {};
    return {};
}

String DragData::asPlainText() const { return {}; }

Vector<String> DragData::asFilenames() const { return {}; }

Color DragData::asColor() const { return {}; }

bool DragData::canSmartReplace() const { return false; }

bool DragData::containsColor() const { return false; }

bool DragData::containsFiles() const { return false; }

unsigned DragData::numberOfFiles() const { return 0; }

bool DragData::shouldMatchStyleOnDrop() const { return false; }
}
