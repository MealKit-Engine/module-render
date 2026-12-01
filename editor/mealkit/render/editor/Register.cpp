#include "mealkit/render/editor/LookdevPanel.h"

#include <memory>

// Adds this module's editor panel (editor Panel.h; called from the engine build's generated createModulePanels())
namespace mealkit::editor {

void registerRenderPanels(PanelList& panels) {
    panels.push_back(std::make_unique<LookdevPanel>());
}

} // namespace mealkit::editor
