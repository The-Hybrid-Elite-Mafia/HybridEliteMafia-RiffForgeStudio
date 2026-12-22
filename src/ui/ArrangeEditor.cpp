#include "ui/ArrangeEditor.hpp"
#include "ui/EngineGlue.hpp"
namespace hem::ui {
bool ArrangeEditor::press(EngineGlue&, ParamBus&, const FaceState&, double, double) { return false; }
void ArrangeEditor::move(EngineGlue&, ParamBus&, const FaceState&, double, double) {}
void ArrangeEditor::release(EngineGlue&, ParamBus&) {}
ArrangeEditor::Hit ArrangeEditor::hitTest(const EngineGlue&, const ParamBus&, const FaceState&, double, double) const { return {}; }
std::string ArrangeEditor::split(EngineGlue&, ParamBus&, const FaceState&, double, double) { return {}; }
std::string ArrangeEditor::remove(EngineGlue&, ParamBus&) { return {}; }
ArrangeEditor::Spot ArrangeEditor::spotAt(const EngineGlue&, const ParamBus&, const FaceState&, double, double) { return {}; }
double ArrangeEditor::sampleAt(const EngineGlue&, const ParamBus&, const FaceState&, double) { return 0; }
double ArrangeEditor::xOf(const EngineGlue&, const ParamBus&, const FaceState&, double) { return 0; }
}
