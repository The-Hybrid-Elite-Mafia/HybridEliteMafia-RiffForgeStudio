#include "ui/SongHistory.hpp"
#include "ui/EngineGlue.hpp"
namespace hem::ui {
void SongHistory::update(EngineGlue&, ParamBus&) {}
void SongHistory::capture(EngineGlue&, ParamBus&) {}
void SongHistory::absorb(EngineGlue&, ParamBus&) {}
std::string SongHistory::undo(EngineGlue&, ParamBus&) { return {}; }
std::string SongHistory::redo(EngineGlue&, ParamBus&) { return {}; }
bool SongHistory::deleteTrack(EngineGlue&, ParamBus&, int) { return false; }
void SongHistory::reset(EngineGlue&, ParamBus&) {}
void SongHistory::finishClosing(EngineGlue&, ParamBus&) {}
}
