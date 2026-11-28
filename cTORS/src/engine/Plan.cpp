#include "Plan.h"

int POSAction::newUID{0};

const vector<int> GetTrainIDs(const PBList<string> &pb_train_ids)
{
    vector<string> trainIDs(pb_train_ids.begin(), pb_train_ids.end());
    vector<int> trains(trainIDs.size());
    transform(trainIDs.begin(), trainIDs.end(), trains.begin(), [](const string &s) -> int
              { return stoi(s); });
    return trains;
}

// Every ShuntingUnit must contain at least one train unit. An empty result here almost
// always means the plan JSON used the old "members" (embedded TrainUnit) field instead
// of "memberIDs" (numeric ID list) - that key is silently dropped by the lenient JSON
// parser rather than rejected, so this check turns that into an early, actionable error
// instead of a confusing crash much later when the (wrongly) empty ID list is used.
const google::protobuf::RepeatedField<google::protobuf::uint64> &GetShuntingUnitMemberIDs(const PB_HIP_ShuntingUnit &su)
{
    if (su.memberids().empty())
        throw invalid_argument("ShuntingUnit '" + std::to_string(su.id()) + "' has no memberIDs in the plan JSON. "
            "Is this a legacy plan using the old 'members' (embedded TrainUnit) field instead of 'memberIDs' (ID list)?");
    return su.memberids();
}

bool RunResult::NextActionForUnitHasTaskType(const vector<PB_HIP_Action> &actions, int index,
                                       const PB_HIP_ShuntingUnit &unit, PB_HIP_PredefinedTaskType type)
{
    const auto &members = GetShuntingUnitMemberIDs(unit);
    for (size_t i = static_cast<size_t>(index) + 1; i < actions.size(); i++)
    {
        const auto &candidate = actions[i].shuntingunit().memberids();
        if (!std::equal(members.begin(), members.end(), candidate.begin(), candidate.end()))
            continue;
        return actions[i].tasktype().predefined() == type;
    }
    return false;
}

bool RunResult::NextActionForUnitIsService(const vector<PB_HIP_Action> &actions, int index,
                                       const PB_HIP_ShuntingUnit &unit)
{
    const auto &members = GetShuntingUnitMemberIDs(unit);
    for (size_t i = static_cast<size_t>(index) + 1; i < actions.size(); i++)
    {
        const auto &candidate = actions[i].shuntingunit().memberids();
        if (!std::equal(members.begin(), members.end(), candidate.begin(), candidate.end()))
            continue;
        // Service tasks are the ones named by a custom ("other") task type.
        return actions[i].tasktype().has_other();
    }
    return false;
}

bool RunResult::NextActionForUnitIsExit(const vector<PB_HIP_Action> &actions, int index,
                                       const PB_HIP_ShuntingUnit &unit)
{
    return NextActionForUnitHasTaskType(actions, index, unit, PB_HIP_PredefinedTaskType::Exit);
}

POSAction &POSAction::operator=(const POSAction &pa)
{
    if (this != &pa)
    {
        id = pa.id;
        suggestedStart = pa.suggestedStart;
        suggestedEnd = pa.suggestedEnd;
        minDuration = pa.minDuration;
        delete action;
        action = pa.action->Clone();
    }
    return *this;
}

string RunResult::FormatExitMismatchError(const vector<ExitCandidate> &candidates,
                                          int actionStart, int actionEnd, const vector<int> &trainIDs)
{
    if (candidates.empty())
        return "No outgoing train found matching train IDs " + Join(trainIDs, "-") + ".";

    vector<string> errorMessages;
    string window = actionStart == actionEnd ? "at " + to_string(actionStart)
                                             : "between " + to_string(actionStart) + " and " + to_string(actionEnd);
    for (const auto &candidate : candidates)
    {
        string message = "Exit of trains " + Join(trainIDs, "-") + " " + window + " does not match outgoing train " +
                         to_string(candidate.id) + ", which departs at " + to_string(candidate.departureTime) + ": ";
        if (actionStart > candidate.departureTime)
            message += "the exit is " + to_string(actionStart - candidate.departureTime) + " s too late.";
        else if (actionEnd < candidate.departureTime)
            message += "the exit is " + to_string(candidate.departureTime - actionEnd) + " s too early.";
        else
            message += "the time fits, so that outgoing train was probably matched by another Exit already.";
        errorMessages.push_back(message);
    }
    return Join(errorMessages.begin(), errorMessages.end(), "\n");
}

// Fixed to enable multi move actions
POSAction POSAction::CreatePOSAction(const Location *location, const Scenario *scenario, const PBAction &pb_action)
{

    string jsonResult;
    auto status = google::protobuf::util::MessageToJsonString(pb_action, &jsonResult);
    if (!status.ok())
    {
        std::cerr << "Failed to convert protobuf to JSON: " << status.ToString() << std::endl;
    }

    int suggestedStartingTime = pb_action.suggestedstartingtime();
    int suggestedEndingTime = pb_action.suggestedfinishingtime();
    int minDuration = pb_action.minimumduration();

    auto &_pb_trainUnitIDs = pb_action.trainunitids();

    vector<int> trainIDs = GetTrainIDs(pb_action.trainunitids());

    SimpleAction *action;

    if (pb_action.has_movement())
    {
        auto track_id = *(pb_action.movement().path().end() - 1);
        const Track *destination = location->GetTrackByID(to_string(track_id));
        // action = new Move(trainIDs, destination); // TODO change to multi-move

        vector<int> trackIDs_mult(pb_action.movement().path().begin(), pb_action.movement().path().end());

        vector<string> tracks(trackIDs_mult.size());
        transform(trackIDs_mult.begin(), trackIDs_mult.end(), tracks.begin(), [](const int &s) -> string
                  { return to_string(s); });

        // Trust the plan's own duration for this move rather than recomputing one from the
        // fixed per-track-type sum: a long multi-hop route can make that sum outlast what the
        // plan scheduled around it, leaving the move still "active" when the plan's next action
        // for this unit (typically EndMove) is due (issue #18).
        action = new MultiMove(trainIDs, tracks, minDuration);
    }
    else if (pb_action.has_task())
    {
        auto &taskType = pb_action.task().type();
        if (taskType.has_predefined())
        {
            auto task = taskType.predefined();
            switch (task)
            {
            case PBPredefinedTaskType::Arrive:
            case PBPredefinedTaskType::StandIn:
                // An inStanding train is already parked when the scenario starts, but
                // TORS still needs an Arrive to put the shunting unit on the yard:
                // ArriveAction::Start is the only thing that calls AddShuntingUnit.
                // The instanding semantics (no arrival track reserved) come from
                // Incoming::IsInstanding(), not from the task type, so the two cases
                // are handled identically here.
                //
                // minDuration carries the case where the train reached the arrival
                // track but its route into the yard wasn't free yet: the plan gives
                // the Arrive itself that duration (see Wait's minDuration usage
                // below for the same pattern), rather than following it with a Wait
                // that would fail legal_on_parking_track_rule on a non-parking
                // arrival track such as a gateway (solver#13).
                action = new Arrive(scenario->GetIncomingByTrainIDs(trainIDs), minDuration);
                break;
            case PBPredefinedTaskType::StandOut:
            {
                // Mirror of StandIn. An outStanding train's Outgoing has time 0 while
                // the StandOut action sits at the end of the scenario, so the time
                // window matching used by the Exit case below cannot be applied;
                // match on train ids among the outStanding requests instead.
                vector<const TrainUnitType *> types;
                for (int id : trainIDs)
                    types.push_back(scenario->GetTrainByID(id)->GetType());

                auto &outgoingTrains = scenario->GetOutgoingTrains();
                auto it = find_if(outgoingTrains.begin(), outgoingTrains.end(),
                                  [&trainIDs, &types, scenario](const Outgoing *out) -> bool
                                  {
                                      return out->IsInstanding() &&
                                             out->GetShuntingUnit()->MatchesTrainIDs(trainIDs, types) &&
                                             scenario->track_exiting_trains.at(out->GetID()) == false;
                                  });
                if (it == outgoingTrains.end())
                    throw invalid_argument("No outStanding train request matches trains " +
                                           Join(trainIDs, "-"));

                action = new Exit(trainIDs, (*it)->GetID(), true);
                scenario->UpdateTrackExitingTrains((*it)->GetID(), true);
                break;
            }
            case PBPredefinedTaskType::Exit:
            {
                // Delta time to allow delays of the departure time

                vector<const TrainUnitType *> types;
                for (int id : trainIDs)
                    types.push_back(scenario->GetTrainByID(id)->GetType());
                int start = pb_action.suggestedstartingtime();
                int end = pb_action.suggestedfinishingtime();

                auto &outgoingTrains = scenario->GetOutgoingTrains();

                map<int, bool> track_exiting_trains(scenario->track_exiting_trains.begin(), scenario->track_exiting_trains.end());

                // If a delay was introduced the actions's suggested finsih (departure time) is increased by this delay
                if (scenario->GetDepartureDelay() != 0)
                {
                    end = end + scenario->GetDepartureDelay();
                    start = start - scenario->GetDepartureDelay();
                }

                auto it = find_if(outgoingTrains.begin(), outgoingTrains.end(),
                                  [start, end, &trainIDs, &types, &track_exiting_trains](const Outgoing *out) -> bool
                                  {
                                      return out->GetTime() >= start &&
                                             out->GetTime() <= end &&
                                             out->GetShuntingUnit()->MatchesTrainIDs(trainIDs, types) &&
                                             track_exiting_trains[out->GetID()] == false;
                                  });
                if (it == outgoingTrains.end())
                {
                    vector<ExitCandidate> candidates;
                    for (const Outgoing *train : outgoingTrains)
                        if (train->GetShuntingUnit()->MatchesTrainIDs(trainIDs, types))
                            candidates.push_back({train->GetID(), train->GetTime()});

                    string errorMessage = RunResult::FormatExitMismatchError(candidates, start, end, trainIDs);

                    const string pathToLocationFile = location->GetLocationFilePath();
                    if (!pathToLocationFile.empty())
                    { // That means that the EVAL_AND_STORE mode was called
                        LocationEngine engine(pathToLocationFile);
                        auto state = engine.StartSession(*scenario);
                        state->file.open(scenario->GetEvaluatiorStoragePath());
                        state->file << errorMessage << "\n";
                        state->file << "The plan is not valid";
                        state->file.close();
                    }
                    throw invalid_argument(errorMessage);
                }

                action = new Exit(trainIDs, (*it)->GetID(), (*it)->IsInstanding());

                if (scenario->track_exiting_trains.find((*it)->GetID()) != scenario->track_exiting_trains.end())
                {
                    scenario->UpdateTrackExitingTrains((*it)->GetID(), true);
                }

                break;
            }
            case PBPredefinedTaskType::Split:
            {
                // TODO how is the split action defined in protobuf? Current implementation: store the IDs of the first train.
                vector<int> firstTrainIDs = GetTrainIDs(pb_action.task().trainunitids());

                // vector<int> copy_firstTrainIDs(firstTrainIDs.end()-1, firstTrainIDs.begin());

                // int index = 0;
                // for(auto id : copy_firstTrainIDs)
                // {
                //     firstTrainIDs[index] = id;
                //     index++;
                // }

                int splitIndex = 1;
                for (auto &id : firstTrainIDs)
                {
                    auto it = find(trainIDs.begin(), trainIDs.end(), id);
                    if (it == trainIDs.end())
                        throw invalid_argument("Train with id " + to_string(id) + " not found in shunting unit " + Join(trainIDs.begin(), trainIDs.end(), ","));
                    int ix = it - trainIDs.begin();
                    splitIndex = ix + 1 > splitIndex ? ix + 1 : splitIndex;
                }

                action = new Split(trainIDs, splitIndex);

                break;
            }
            case PBPredefinedTaskType::Combine:
            {
                // TODO how is the combine action defined in protobuf? Current implementation: store the IDs of the second train.
                auto secondTrainIDs = GetTrainIDs(pb_action.task().trainunitids());
                action = new Combine(trainIDs, secondTrainIDs);

                break;
            }
            case PBPredefinedTaskType::Reverse:
                action = new Setback(trainIDs);
                break;
            case PBPredefinedTaskType::Break:
                action = new Wait(trainIDs);
                break;
            case PBPredefinedTaskType::BeginMove: // TEMP
                action = new BeginMove(trainIDs);
                break;                          // TEMP
            case PBPredefinedTaskType::EndMove: // TEMP
                action = new EndMove(trainIDs);
                break; // TEMP
            case PBPredefinedTaskType::NonService:
                throw invalid_argument("Non-service tasks not implemented.");
            case PBPredefinedTaskType::Move:
                throw invalid_argument("Move task type not used. Use POSMovement instead.");
            default:
                throw invalid_argument("Invalid predefined task type " + to_string(task));
            }
        }
        else
        {
            // A service task belongs to whichever individual member of the (possibly
            // coupled) shunting unit actually needs it in the scenario - not
            // necessarily the first train unit id listed on the action. Two coupled
            // units travel together, so the plan's action lists both member ids even
            // though only one of them may have this task (issue #25).
            auto taskTypeString = taskType.other();
            const Train *train = nullptr;
            vector<Task> tasks;
            vector<Task>::const_iterator it;
            for (int id : trainIDs)
            {
                const Train *candidate = scenario->GetTrainByID(id);
                tasks = scenario->GetTasksForTrain(candidate);
                it = find_if(tasks.begin(), tasks.end(), [taskTypeString](auto &t) -> bool
                             { return t.taskType == taskTypeString; });
                if (it != tasks.end())
                {
                    train = candidate;
                    break;
                }
            }
            if (train == nullptr)
                throw invalid_argument("Could not find task " + taskTypeString + " for any of trains " + Join(trainIDs, "-"));
            const Facility *facility = location->GetFacilityByID(pb_action.task().facilities().at(0).id());
            action = new Service(trainIDs, *it, *train, facility);
        }
    }
    else
    {
        // Pass the plan's own duration through, so the wait does not stretch to the
        // next queued event and eat the time reserved for what follows it.
        action = new Wait(trainIDs, minDuration);
    }
    return POSAction(suggestedStartingTime, suggestedEndingTime, minDuration, action);
}

void POSAction::Serialize(const LocationEngine &engine, const State *state, PBAction *pb_action) const
{
    pb_action->set_suggestedstartingtime(suggestedStart);
    pb_action->set_suggestedfinishingtime(suggestedEnd);
    pb_action->set_minimumduration(minDuration);
    debug_out("Serialize train ids");
    for (auto &t : action->GetTrainIDs())
    {
        *(pb_action->add_trainunitids()) = to_string(t);
    }
    if (instanceof<Move>(action))
    {
        debug_out("Serialize move action");
        auto move = dynamic_cast<const Move *>(action);
        auto pb_move = pb_action->mutable_movement();
        auto path = engine.GetPath(state, *move);
        auto su = state->GetShuntingUnitByTrainIDs(move->GetTrainIDs());
        for (auto t : path.route)
        {
            pb_move->add_path(stoi(t->GetID()));
        }
        auto current = state->GetPosition(su);
        auto previous = state->GetPrevious(su);
        auto destination = engine.GetLocation().GetTrackByID(move->GetDestinationID());
        auto prev_destination = prev(path.route.back());
        pb_move->set_fromside(current->IsASide(previous) ? PBSide::B : PBSide::A);
        pb_move->set_toside(destination->IsASide(prev_destination) ? PBSide::A : PBSide::B);
        pb_move->set_order(0);
    }
    else if (instanceof<Wait>(action))
    {
        auto pb_wait = pb_action->mutable_break_();
    }
    else
    {
        auto pb_task = pb_action->mutable_task();
        auto pb_task_type = pb_task->mutable_type();
        if (instanceof<Service>(action))
        {
            auto service = dynamic_cast<const Service *>(action);
            auto facility = engine.GetLocation().GetFacilityByID(service->GetFacilityID());
            pb_task_type->set_other(service->GetTask().taskType);
            pb_task->set_location(stoi(facility->GetTracks().at(0)->GetID()));
            auto pb_facility = pb_task->add_facilities();
            pb_facility->set_id(facility->GetID());
            pb_task->add_trainunitids(to_string(service->GetTrain().GetID()));
        }
        else if (instanceof<Split>(action))
        {
            pb_task_type->set_predefined(PBPredefinedTaskType::Split);
            auto split = dynamic_cast<const Split *>(action);
            debug_out("Serialize split action " + split->toString() + " #trains: " + to_string(split->GetTrainIDs().size()));
            // TODO how is the split action defined in protobuf? Current implementation: store the IDs of the first train.
            for (int i = 0; i < split->GetSplitIndex(); i++)
            {
                debug_out("Serialize split action: " + to_string(i));
                pb_task->add_trainunitids(to_string(split->GetTrainIDs().at(i)));
            }
        }
        else if (instanceof<Combine>(action))
        {
            pb_task_type->set_predefined(PBPredefinedTaskType::Combine);
            auto combine = dynamic_cast<const Combine *>(action);
            // TODO how is the combine action defined in protobuf? Current implementation: store the IDs of the second train.
            for (auto &t : combine->GetSecondTrainIDs())
                pb_task->add_trainunitids(to_string(t));
        }
        else if (instanceof<Setback>(action))
        {
            pb_task_type->set_predefined(PBPredefinedTaskType::Reverse);
        }
        else if (instanceof<Arrive>(action))
        {
            pb_task_type->set_predefined(PBPredefinedTaskType::Arrive);
        }
        else if (instanceof<Exit>(action))
        {
            pb_task_type->set_predefined(PBPredefinedTaskType::Exit);
        }
        else if (instanceof<BeginMove>(action))
        {                                                                  // TEMP
            pb_task_type->set_predefined(PBPredefinedTaskType::BeginMove); // TEMP
        }
        else if (instanceof<EndMove>(action))
        {                                                                // TEMP
            pb_task_type->set_predefined(PBPredefinedTaskType::EndMove); // TEMP
        }
        else
        {
            throw invalid_argument("Action serialization not implemented for action " + action->toString());
        }
    }
}

POSPlan POSPlan::CreatePOSPlan(const Location *location, const Scenario *scenario, const PBPOSPlan &pb_plan)
{

    vector<PBAction> pb_actions(pb_plan.actions().begin(), pb_plan.actions().end());
    vector<POSAction> actions;

    for (PBAction _action : pb_actions)
    {
        string jsonResult;
        auto status = google::protobuf::util::MessageToJsonString(_action, &jsonResult);
        if (!status.ok())
        {
            std::cerr << "Failed to convert protobuf to JSON: " << status.ToString() << std::endl;
        }
    }

    transform(pb_actions.begin(), pb_actions.end(), back_inserter(actions),
              [location, scenario](const PBAction &pba) -> const POSAction
              { return POSAction::CreatePOSAction(location, scenario, pba); });

    return POSPlan(actions);
}

void POSPlan::Serialize(LocationEngine &engine, const Scenario &scenario, PBPOSPlan *pb_plan) const
{
    auto state = engine.StartSession(scenario);
    auto it = actions.begin();
    while (it != actions.end())
    {
        try
        {
            std::cout << "Serializing T=" + to_string(state->GetTime()) + ". A=" + it->GetAction()->toString() + " at T=" + to_string(it->GetSuggestedStart()) + "." + "\n";
            engine.Step(state);
            debug_out("Finished Step Update [T=" + to_string(state->GetTime()) + "].");
            if (state->GetTime() >= it->GetSuggestedStart())
            {

                if (instanceof<Wait>(it->GetAction()))
                {
                    // Added by R.G. Kromes:
                    // needed to be able to apply wait action from HIP plans
                    auto pb_action = pb_plan->add_actions();
                    debug_out("Serialize action");
                    it->Serialize(engine, state, pb_action);
                    debug_out("Finish Serialize action");
                    // SKIP
                }
                else if (true || (!instanceof<BeginMove>(it->GetAction()) && !instanceof<EndMove>(it->GetAction())))
                {
                    auto pb_action = pb_plan->add_actions();
                    debug_out("Serialize action");
                    it->Serialize(engine, state, pb_action);
                    debug_out("Finish Serialize action");
                }
                debug_out("Apply action");
                engine.ApplyAction(state, *(it->GetAction()));
                debug_out("End action");
                it++;
            }
        }
        catch (ScenarioFailedException e)
        {
            cout << "Scenario failed.\n";
            pb_plan->set_feasible(false);
            break;
        }
    }
    pb_plan->set_feasible(state->GetShuntingUnits().size() == 0);
    engine.EndSession(state);
}

void POSPlan::SerializeToFile(LocationEngine &engine, const Scenario &scenario, const string &outfile) const
{
    PBPOSPlan pb_plan;
    debug_out("Start Serializing plan.")
        Serialize(engine, scenario, &pb_plan);
    debug_out("End Serializing plan.")
        parse_pb_to_json(outfile, pb_plan);
}

void RunResult::Serialize(LocationEngine &engine, PBRun *pb_run) const
{
    pb_run->set_location(location);
    scenario.Serialize(pb_run->mutable_scenario());
    plan.Serialize(engine, scenario, pb_run->mutable_plan());
    pb_run->set_feasible(feasible);
}

void RunResult::SerializeToFile(LocationEngine &engine, const string &outfile) const
{
    PBRun pb_run;
    Serialize(engine, &pb_run);
    parse_pb_to_json(outfile, pb_run);
}

RunResult *RunResult::CreateRunResult(const Engine &engine, const PBRun &pb_run)
{
    string locationString = pb_run.location();
    auto &location = engine.GetLocation(locationString);
    return CreateRunResult(&location, pb_run);
}

RunResult *RunResult::CreateRunResult(const Location *location, const PBRun &pb_run)
{
    Scenario scenario = Scenario(pb_run.scenario(), *location);

    POSPlan plan = POSPlan::CreatePOSPlan(location, &scenario, pb_run.plan());
    bool feasible = pb_run.feasible();
    return new RunResult(location->GetLocationFilePath(), scenario, plan, feasible);
}

PBAction RunResult::MergeCombineActions(const vector<PBAction> &combineActions)
{
    // The action's own trainUnitIds are the front operand and the task's are the
    // rear one; CombineActionGenerator resolves each separately and requires them
    // to be two distinct shunting units.
    //
    // Both lists arrive holding combineActions[0]'s units, because every action
    // has its members copied into trainUnitIds before the task-type switch and the
    // Combine case copies them into the task as well. So keep the first action as
    // the front operand and rebuild the rear operand from the rest. Clearing only
    // one of the two lists would leave the first unit present in both operands,
    // which cannot resolve to a single unit.
    PBAction merged = combineActions.at(0);

    PBTaskAction *task_action = merged.mutable_task();
    task_action->mutable_trainunitids()->Clear();

    for (size_t i = 1; i < combineActions.size(); i++)
    {
        // A combine action may itself cover multiple units.
        for (auto &unit : combineActions[i].trainunitids())
        {
            task_action->add_trainunitids(unit);
        }
    }
    return merged;
}

PBAction RunResult::CreateBeginMoveAction(PB_HIP_Action &pb_hip_action)
{
    PBAction PBaction;

    PBaction.set_suggestedstartingtime(pb_hip_action.starttime());
    PBaction.set_suggestedfinishingtime(pb_hip_action.starttime());

    PB_HIP_ShuntingUnit pb_shuntingUnit = pb_hip_action.shuntingunit();

    for (google::protobuf::uint64 trainUnitId : GetShuntingUnitMemberIDs(pb_shuntingUnit))
    {
        PBaction.add_trainunitids(to_string(trainUnitId));
    }

    PBTaskAction *task_action = PBaction.mutable_task();

    PBTaskType *taskType = task_action->mutable_type();

    taskType->set_predefined(PBPredefinedTaskType::BeginMove);

    return PBaction;
}

PBAction RunResult::CreateEndMoveAction(PB_HIP_Action &pb_hip_action)
{
    PBAction PBaction;

    PBaction.set_suggestedstartingtime(pb_hip_action.endtime());
    PBaction.set_suggestedfinishingtime(pb_hip_action.endtime());

    PB_HIP_ShuntingUnit pb_shuntingUnit = pb_hip_action.shuntingunit();

    for (google::protobuf::uint64 trainUnitId : GetShuntingUnitMemberIDs(pb_shuntingUnit))
    {
        PBaction.add_trainunitids(to_string(trainUnitId));
    }

    PBTaskAction *task_action = PBaction.mutable_task();

    PBTaskType *taskType = task_action->mutable_type();

    taskType->set_predefined(PBPredefinedTaskType::EndMove);

    return PBaction;
}

// Compares two neighbooring action by their start time and duration
// if result is positive than pb_action1 should be placed after pb_action2 in the
// actions vector
int compare_helperfunction(PBAction pb_action1, PBAction pb_action2)
{
    int start1 = pb_action1.suggestedstartingtime();
    int start2 = pb_action2.suggestedstartingtime();

    int finish1 = pb_action1.suggestedfinishingtime();
    int finish2 = pb_action2.suggestedfinishingtime();

    // Compute durations
    int duration1 = finish1 - start1;
    int duration2 = finish2 - start2;

    // Primary sort: suggestedStartingTime
    if (start1 != start2)
        return start1 - start2;

    // Secondary sort: duration (if same starting time)
    return duration1 - duration2;
}

// The actions vector is sorted by the start time and the duration of the actions
// in a Increasing order, Arrive actions have to be before the BeginMove
void sort_actions_helperfunction(vector<PBAction> &actions)
{
    int n = actions.size();
    for (int i = 0; i < n; i++)
    {
        for (int j = 0; j < n - i - 1; j++)
        {
            int compare_res = compare_helperfunction(actions[j], actions[j + 1]);
            if (compare_res > 0)
            {
                swap(actions[j], actions[j + 1]);
            }
            else if (compare_res == 0)
            {
                if (actions[j + 1].task().type().predefined() == PBPredefinedTaskType::Arrive)
                    swap(actions[j], actions[j + 1]);
            }
        }
    }
}

/** Identify a HIP action in an error message by its position in the plan,
 * its start time and its shunting unit. */
static string DescribeHIPAction(const PB_HIP_Action &hip_action, int index)
{
    return "Plan action " + to_string(index) + " (start time " + to_string(hip_action.starttime()) +
        ", shunting unit " + to_string(hip_action.shuntingunit().id()) + ")";
}

RunResult *RunResult::CreateRunResult(const PB_HIP_Plan &pb_hip_plan, string scenarioFileString, const Location *location, const string &pathToStoreEval, int departureDelay)
{
    PBRun pb_run;

    PBPOSPlan pb_plan;

    vector<PBAction> pb_actions;

    vector<PBAction> pb_split_actions;

    vector<PBAction> pb_combine_actions;

    vector<PBAction> pb_combne_actions;

    vector<PB_HIP_Action> pb_action(pb_hip_plan.actions().begin(), pb_hip_plan.actions().end());

    int index = 0;
    // Iterate over all the HIP action
    for (PB_HIP_Action &hip_action : pb_action)
    {

        PBAction action_;

        action_.set_suggestedstartingtime(hip_action.starttime());
        action_.set_suggestedfinishingtime(hip_action.endtime());

        if (hip_action.endtime() - hip_action.starttime() != 0)
            action_.set_minimumduration(hip_action.endtime() - hip_action.starttime());

        PB_HIP_ShuntingUnit hip_shuntingUnit = hip_action.shuntingunit();

        for (google::protobuf::uint64 trainUnitId : GetShuntingUnitMemberIDs(hip_shuntingUnit))
        {
            action_.add_trainunitids(to_string(trainUnitId));
        }

        PB_HIP_TaskType taskType = hip_action.tasktype();

        // test if predefined or other field is defined
        if (taskType.has_predefined())
        {

            switch (taskType.predefined())
            {
            case PB_HIP_PredefinedTaskType::Move:
            {

                // Zero movement in HIP might be generated for HIP specific reasons
                // but a Zero movement is seen as an error by TORS
                if (hip_action.endtime() - hip_action.starttime() == 0)
                {
                    cerr << "Warning: " << DescribeHIPAction(hip_action, index)
                         << " is a Move with zero duration; skipping it as a no-op." << endl;
                    break;
                }

                // A Move with no resources moves the unit zero track parts (path would
                // collapse to just hip_action.location(), a single entry with no distinct
                // previous track - issue #31); the solver emits this for a unit staying
                // where it already is. Genuine and harmless, but still worth surfacing -
                // it's a no-op the solver could just as well not have emitted at all.
                if (hip_action.resources_size() == 0)
                {
                    cerr << "Warning: " << DescribeHIPAction(hip_action, index)
                         << " is a Move with no resources (zero distance); skipping it as a no-op." << endl;
                    break;
                }

                PBMovementAction *move_action = action_.mutable_movement();

                move_action->add_path(hip_action.location());

                for (PB_HIP_Recource resource : hip_action.resources())
                {
                    // The solver emits resources as { "kind": "trackPart"|"facility", "id": N },
                    // not the trackPartId/facilityId oneof the proto's `resource` field expects,
                    // so trackpartid()/facilityid() are never actually populated - use kind()/id().
                    move_action->add_path(resource.id());
                }

                PBAction BeginMoveAction = RunResult::CreateBeginMoveAction(hip_action);

                pb_actions.push_back(BeginMoveAction);

                pb_actions.push_back(action_);

                // A movement that leads straight into an Exit, or into a Reverse, gets
                // no EndMove: the unit is leaving the yard, or about to reverse and
                // carry straight on - neither is coming to rest. That has to be asked
                // of this shunting unit's own next action, not of whichever action
                // happens to come next in the plan — the actions of all units are
                // interleaved by time, so another unit's action in between used to
                // produce a spurious EndMove on the gateway, which the parking rules
                // then rejected. Reaching the end of the plan is also a valid answer,
                // and indexing one past the end was undefined behaviour. Without the
                // Reverse case, a Move ending on a non-parking track (e.g. the
                // gateway) to do a Reverse got the same spurious rejection -
                // the unit was never parking there, just reversing.
                // Likewise a movement into a Service: the unit stops on the facility
                // track only to be serviced, which is not parking, so a track with
                // parkingAllowed=false must not reject it (issue #49). A Wait there,
                // or anything else that is not a service, still gets its EndMove.
                bool nextEndsMoveAnyway = RunResult::NextActionForUnitIsExit(pb_action, index, hip_shuntingUnit) ||
                    RunResult::NextActionForUnitHasTaskType(pb_action, index, hip_shuntingUnit,
                                                             PB_HIP_PredefinedTaskType::Reverse) ||
                    RunResult::NextActionForUnitIsService(pb_action, index, hip_shuntingUnit);
                if (!nextEndsMoveAnyway)
                {
                    PBAction EndMoveAction = RunResult::CreateEndMoveAction(hip_action);

                    pb_actions.push_back(EndMoveAction);
                }
                break;
            }
            case PB_HIP_PredefinedTaskType::Split:
            {
                PBTaskAction *task_action = action_.mutable_task();
                PBTaskType *taskType = task_action->mutable_type();

                taskType->set_predefined(PBPredefinedTaskType::Split);

                auto &trainUnitIds = GetShuntingUnitMemberIDs(hip_shuntingUnit);

                task_action->add_trainunitids(to_string(trainUnitIds[0]));

                pb_actions.push_back(action_);

                break;
            }
            case PB_HIP_PredefinedTaskType::Combine:
            {
                PBTaskAction *task_action = action_.mutable_task();
                PBTaskType *taskType = task_action->mutable_type();

                taskType->set_predefined(PBPredefinedTaskType::Combine);

                for (google::protobuf::uint64 trainUnitId : GetShuntingUnitMemberIDs(hip_shuntingUnit))
                {
                    task_action->add_trainunitids(to_string(trainUnitId));
                }

                pb_combne_actions.push_back(action_);

                break;
            }

            case PB_HIP_PredefinedTaskType::Wait:
            {
                action_.mutable_break_();
                pb_actions.push_back(action_);

                break;
            }
            case PB_HIP_PredefinedTaskType::Reverse:
            {
                // A shunting unit reversing direction in place (no track change).
                // POSPlan::CreatePOSPlan already turns PBPredefinedTaskType::Reverse
                // into a real Setback action - this HIP-format conversion was simply
                // missing the case, so it silently dropped the task (see
                // doc/known-issue-plan-type.md).
                PBTaskAction *task_action = action_.mutable_task();

                PBTaskType *taskType = task_action->mutable_type();

                taskType->set_predefined(PBPredefinedTaskType::Reverse);

                pb_actions.push_back(action_);

                break;
            }
            case PB_HIP_PredefinedTaskType::Arrive:
            {

                PBTaskAction *task_action = action_.mutable_task();

                PBTaskType *taskType = task_action->mutable_type();

                taskType->set_predefined(PBPredefinedTaskType::Arrive);

                pb_actions.push_back(action_);

                break;
            }
            case PB_HIP_PredefinedTaskType::Exit:
            {

                PBTaskAction *task_action = action_.mutable_task();

                PBTaskType *taskType = task_action->mutable_type();

                taskType->set_predefined(PBPredefinedTaskType::Exit);

                pb_actions.push_back(action_);

                break;
            }
            case PB_HIP_PredefinedTaskType::StandIn:
            {
                PBTaskAction *task_action = action_.mutable_task();

                PBTaskType *taskType = task_action->mutable_type();

                taskType->set_predefined(PBPredefinedTaskType::StandIn);

                pb_actions.push_back(action_);

                break;
            }
            case PB_HIP_PredefinedTaskType::StandOut:
            {
                PBTaskAction *task_action = action_.mutable_task();

                PBTaskType *taskType = task_action->mutable_type();

                taskType->set_predefined(PBPredefinedTaskType::StandOut);

                pb_actions.push_back(action_);

                break;
            }

            default:
                // Silently dropping the action here would evaluate the plan as if it
                // were never there (see issue #28); reject it, as CreatePOSAction does.
                throw invalid_argument(DescribeHIPAction(hip_action, index) + " has predefined task type " +
                    HIP_protos::PredefinedTaskType_Name(taskType.predefined()) +
                    ", which the Solver-format plan conversion does not support.");
            }
        }
        else if (taskType.has_other())
        {
            PBTaskAction *task_action = action_.mutable_task();

            PBTaskType *taskType_ = task_action->mutable_type();

            taskType_->set_other(taskType.other());

            task_action->set_location(hip_action.location());

            for (google::protobuf::uint64 trainUnitId : GetShuntingUnitMemberIDs(hip_shuntingUnit))
            {
                task_action->add_trainunitids(to_string(trainUnitId));
            }

            for (PB_HIP_Recource resource : hip_action.resources())
            {
                // See the analogous comment in the Move case above: use kind()/id(),
                // not the never-populated facilityid() oneof accessor.
                PBFacilityInstance *facilites = task_action->add_facilities();
                facilites->set_id(resource.id());
            }

            pb_actions.push_back(action_);
        }
        else
        {
            // Neither oneof member is set. Since parse_json_to_pb ignores unknown
            // fields, protobuf also skips an unknown enum name there, so this is
            // what a misspelled or renamed task type (e.g. "Setback" after it
            // became "Reverse") ends up as - reject it instead of dropping the
            // action without a trace (issue #28).
            throw invalid_argument(DescribeHIPAction(hip_action, index) +
                " has no task type; its taskType is missing, or its predefined name is not a known PredefinedTaskType.");
        }

        string jsonResult;
        auto status = google::protobuf::util::MessageToJsonString(action_, &jsonResult);
        if (!status.ok())
        {
            std::cerr << "Failed to convert protobuf to JSON: " << status.ToString() << std::endl;
        }

        index++;
    }

    // post-process combine actions
    std::map<int, std::vector<PBAction>> startTimeToCombineActions;

    for (auto &combine_action : pb_combne_actions)
    {
        startTimeToCombineActions[combine_action.suggestedstartingtime()].push_back(combine_action);
    }

    for (auto &[startTime, combine_actions] : startTimeToCombineActions)
    {
        pb_actions.push_back(RunResult::MergeCombineActions(combine_actions));
    }

    // Sort actions by start time and duration
    sort_actions_helperfunction(pb_actions);

    // Add actions to plan
    for (auto &action : pb_actions)
    {
        string jsonResult;
        auto status = google::protobuf::util::MessageToJsonString(action, &jsonResult);
        if (!status.ok())
        {
            std::cerr << "Failed to convert protobuf to JSON: " << status.ToString() << std::endl;
        }
        // cout << "Action : " << jsonResult << endl;

        PBAction *action_ = pb_plan.add_actions();
        action_->CopyFrom(action);
        // *pb_plan.add_actions() = action;
    }

    pb_run.mutable_plan()->CopyFrom(pb_plan);

    // Add default location path to the plan
    pb_run.set_location(".");

    Scenario scenario = Scenario(scenarioFileString, *location);

    // Add delay to the departure time, if not spceified the delay is 0 by default
    scenario.InitDepartureDelay(departureDelay);

    if (!pathToStoreEval.empty())
        scenario.SetEvaluatiorStoragePath(pathToStoreEval);

    POSPlan plan = POSPlan::CreatePOSPlan(location, &scenario, pb_plan);
    plan.SetSchemaVersion(pb_hip_plan.has_schemaversion() ? pb_hip_plan.schemaversion() : 1);

    switch (pb_hip_plan.feasibility())
    {
    case PB_HIP_Feasibility::Feasible:
        plan.SetFeasibility(Feasibility::Feasible);
        break;
    case PB_HIP_Feasibility::Infeasible:
        plan.SetFeasibility(Feasibility::Infeasible);
        break;
    default:
        plan.SetFeasibility(Feasibility::Unknown);
        break;
    }
    if (pb_hip_plan.has_origin())
        plan.SetOrigin(pb_hip_plan.origin());
    if (pb_hip_plan.has_cost())
        plan.SetCost(pb_hip_plan.cost());
    if (pb_hip_plan.has_costdetails())
        plan.SetCostDetails(pb_hip_plan.costdetails());

    bool feasible = pb_run.feasible();

    return new RunResult(location->GetLocationFilePath(), scenario, plan, feasible);
}

void GetRunResultProto(string planFileString, PBRun &pb_runResult)
{
    fs::path planFilePath(planFileString);
    parse_json_to_pb(planFilePath, &pb_runResult);
    require_essential_content(planFilePath, pb_runResult.plan().actions_size() > 0, "actions in its plan");
}

void ParseHIP_PlanFromJson(string planFileString, PB_HIP_Plan &pb_hip_plan)
{
    fs::path planFilePath(planFileString);
    parse_json_to_pb(planFilePath, &pb_hip_plan);
    require_essential_content(planFilePath, pb_hip_plan.actions_size() > 0, "actions");
}
