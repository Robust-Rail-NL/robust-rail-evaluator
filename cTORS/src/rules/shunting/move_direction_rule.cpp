#include "BusinessRules.h"

/**
 * Validates a MoveAction for the given state.
 * The MoveAction is invalid iff
 * 1. The ShuntingUnit is not in neutral, and the first track after its current one is the
 *    track it came from: leaving by the side it entered is a change of direction, which a
 *    plan must show as an explicit Reverse action (that action turns the unit around),
 *    unless
 * 2. the unit has been standing still for at least as long as such a Reverse takes
 *    (ShuntingUnit::GetSetbackTime): the wait then covers the change of cab. A Move straight
 *    after the previous one, or after a wait that is too short, still needs the Reverse.
 *    A standing train that has not moved yet is exempt: it has no direction of travel, its
 *    `previous` is only the entry track of its scenario entry.
 *
 * The generators already respect this (GetNeighborPath continues from the previous track);
 * a plan replays explicit track lists, so only this rule can catch it.
 * A plan declaring schemaVersion >= REVERSE_REQUIRED_SCHEMA_VERSION is rejected; an older
 * (or unversioned) plan is only warned, as for the saw movement in blocked_track_rule.
 * @return A pair describing 1) whether the action is valid, and 2) if not, why
 */
pair<bool, string> move_direction_rule::IsValid(const State* state, const Action* action) const {
	auto ma = dynamic_cast<const MoveAction*>(action);
	if (ma == nullptr) return make_pair(true, "");
	auto su = action->GetShuntingUnit();
	auto& suState = state->GetShuntingUnitState(su);
	auto& tracks = ma->GetTracks();
	if (suState.inNeutral || suState.standing || suState.previous == nullptr || tracks.size() < 2) return make_pair(true, "");
	if (tracks[1] != suState.previous) return make_pair(true, "");
	int idle = state->GetTime() - suState.stoppedAt;
	int reverseTime = su->GetSetbackTime(suState.frontTrain, true, true);
	if (idle >= reverseTime) return make_pair(true, "");
	string waited = "after waiting " + to_string(idle) + " s (a Reverse takes " + to_string(reverseTime) + " s)";
	if (state->GetPlanSchemaVersion() >= REVERSE_REQUIRED_SCHEMA_VERSION) {
		return make_pair(false, "Move action of ShuntingUnit-" + su->toString() + " leaves Track " + suState.position->toString() +
			" towards Track " + tracks[1]->toString() + ", the track it came from, " + waited + ", with no explicit Reverse action. "
			"Plans declaring schemaVersion " + to_string(REVERSE_REQUIRED_SCHEMA_VERSION) + " or later must "
			"use an explicit Reverse action to change direction.");
	}
	cerr << "WARNING: Move action of ShuntingUnit-" << su->toString() << " leaves Track " << suState.position->toString()
		 << " towards Track " << tracks[1]->toString() << ", the track it came from, " << waited << ", with no explicit Reverse action. "
		 << "This plan shape is deprecated and will be rejected for any plan declaring schemaVersion "
		 << REVERSE_REQUIRED_SCHEMA_VERSION << " or later." << endl;
	return make_pair(true, "");
}
