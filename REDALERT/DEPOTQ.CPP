/***********************************************************************************************
 * DEPOTQ.CPP -- Smart service depot queue (AI-Boost).                                         *
 *                                                                                             *
 *  A service depot can hold radio contact with one object at a time, and the original code    *
 *  used that contact as the queue: whoever was ordered in first held the depot from the       *
 *  moment of the order, however far away it was, and everybody else polled the depot until    *
 *  one of them happened to ask at the right moment. Aircraft could not wait at all.           *
 *                                                                                             *
 *  Here, being on the way to a depot is only a claim. Radio contact -- the right to use the   *
 *  pad -- is handed out by Depot_Queue_AI() to the best object that is ready to use it now:   *
 *  a vehicle that is close by or already parked and waiting, or an aircraft standing by at    *
 *  its own helipad or airstrip.                                                               *
 *                                                                                             *
 *  The bookkeeping lives in tickets kept outside of the game objects, so the layout of saved  *
 *  games does not change. Tickets are not saved. A vehicle that is on its way to a depot when *
 *  a game is loaded simply gets a new one.                                                    *
 *=============================================================================================*/

#include <vector>

#include "function.h"
#include "depotq.h"

/*
**	Tuning. Times are in game frames unless the name says otherwise, distances in leptons.
*/
static int const DISPATCH_RATE = 8;							// Frames between passes over the queue.
static int const GROUP_WINDOW = TICKS_PER_SECOND;		// Orders this close together are one group order.
static int const READY_DISTANCE = 0x0380;					// A moving vehicle this close may be given the pad.
static int const SWITCH_GAIN = TICKS_PER_SECOND*12;		// Only change depots to save at least this much.
static int const SWITCH_DELAY = TICKS_PER_SECOND*15;	// Stay with a depot for at least this long.
static int const STALL_TIME = TICKS_PER_SECOND*6;		// The pad holder must make progress this often.
static int const RETRY_DELAY = TICKS_PER_SECOND*10;	// Wait before calling the same object again.
static int const AIR_CALL_TIME = TICKS_PER_SECOND*10;	// How long the pad is held for a called aircraft to take off.
static int const AIR_OVERHEAD = TICKS_PER_SECOND*4;	// Taking off and landing.
static int const REPAIR_STEP_TIME = 14;					// Frames per repair step (depot animation length).
static int const BOX_DISTANCE = 0x0280;					// Vehicles this close can be in the way of one leaving.
static int const CLEAR_DISTANCE = 0x0600;				// Where they are sent if they are.
static int const NEAR_PAD_DISTANCE = 0x0500;				// Parked this close to a helipad counts as being home.
static int const AIR_MIN_CREDITS = 100;					// Same reserve the computer keeps before repairing aircraft.

struct DepotTicketType {
	TARGET Who;				// Object this ticket belongs to.
	TARGET Depot;			// Depot it is queued for.
	long OrderFrame;		// When the player gave the order (0 if there was no player order).
	long ReadyFrame;		// When it became ready to be served (0 if it is not ready yet).
	long NextTry;			// Do not call it before this frame.
	long NextSwitch;		// Do not send it to another depot before this frame.
	long CallFrame;		// When it was last given the pad.
	int CallDistance;		// Distance to the pad when progress was last checked.
	bool IsGroup;			// Part of a group order, so it may be moved to another depot.
	bool IsAuto;			// Damaged aircraft that nobody gave an order to.
	bool IsCalled;			// Aircraft that has been called and is on its way.
};

static std::vector<DepotTicketType> Tickets;
static long LastFrame = 0;


/***********************************************************************************************
**	Small helpers.
*/
static DepotTicketType * Find_Ticket(TARGET who)
{
	for (size_t index = 0; index < Tickets.size(); index++) {
		if (Tickets[index].Who == who) return(&Tickets[index]);
	}
	return(NULL);
}


static void Drop_Ticket(TARGET who)
{
	for (size_t index = 0; index < Tickets.size(); index++) {
		if (Tickets[index].Who == who) {
			Tickets.erase(Tickets.begin() + index);
			return;
		}
	}
}


static DepotTicketType & New_Ticket(TARGET who, TARGET depot)
{
	Drop_Ticket(who);

	DepotTicketType ticket;
	memset(&ticket, 0, sizeof(ticket));
	ticket.Who = who;
	ticket.Depot = depot;
	Tickets.push_back(ticket);
	return(Tickets.back());
}


static void Log(char const * text, TechnoClass const * techno, BuildingClass const * depot)
{
	if (!Rule.SmartDepotQueueLog) return;

	char buffer[200];
	sprintf(buffer, "DepotQueue: %s -- %s #%d (%d%%), depot #%d, frame %ld", text,
		techno->Techno_Type_Class()->IniName, (int)Target_Value(techno->As_Target()),
		(int)((techno->Strength * 100) / max((int)techno->Techno_Type_Class()->MaxStrength, 1)),
		(depot != NULL) ? (int)Target_Value(depot->As_Target()) : -1, (long)Frame);
	GlyphX_Debug_Print(buffer);
}


static int Health_Percent(TechnoClass const * techno)
{
	return((techno->Strength * 100) / max((int)techno->Techno_Type_Class()->MaxStrength, 1));
}


/*
**	Is there anything for a depot to do? Minelayers also come to a depot for more mines.
*/
static bool Needs_Service(TechnoClass const * techno)
{
	if (techno->Health_Ratio() < Rule.ConditionGreen) return(true);
	if (techno->What_Am_I() == RTTI_UNIT && *((UnitClass const *)techno) == UNIT_MINELAYER) {
		return(techno->Ammo < techno->Techno_Type_Class()->MaxAmmo);
	}
	return(false);
}


static MissionType Current_Order(TechnoClass const * techno)
{
	return((techno->MissionQueue != MISSION_NONE) ? techno->MissionQueue : techno->Mission);
}


static bool Is_Working_Depot(BuildingClass const * building)
{
	return(building != NULL &&
		building->IsActive &&
		!building->IsInLimbo &&
		building->Strength > 0 &&
		*building == STRUCT_REPAIR &&
		building->Mission != MISSION_CONSTRUCTION &&
		building->Mission != MISSION_DECONSTRUCTION &&
		building->BState != BSTATE_CONSTRUCTION);
}


static bool Is_On_Pad(TechnoClass const * techno, BuildingClass const * depot)
{
	if (techno->What_Am_I() == RTTI_AIRCRAFT && ((AircraftClass const *)techno)->Height > 0) return(false);
	return(Map[techno->Center_Coord()].Cell_Building() == depot);
}


/*
**	Returns with whoever is physically standing on the pad, in radio contact or not.
*/
static TechnoClass * Pad_Occupant(BuildingClass const * depot)
{
	ObjectClass * object = Map[depot->Center_Coord()].Cell_Occupier();
	while (object != NULL && object->IsActive) {
		if (object != depot && object->Is_Techno()) return((TechnoClass *)object);
		object = object->Next;
	}
	return(NULL);
}


static int Travel_Time(TechnoClass const * techno, BuildingClass const * depot)
{
	int time = techno->Distance(depot) / max((int)techno->Techno_Type_Class()->MaxSpeed, 1);
	if (techno->What_Am_I() == RTTI_AIRCRAFT) time += AIR_OVERHEAD;
	return(time);
}


static int Repair_Time(TechnoClass const * techno)
{
	int step = max(techno->Techno_Type_Class()->Repair_Step(), 1);
	int missing = max((int)techno->Techno_Type_Class()->MaxStrength - (int)techno->Strength, 0);
	return(((missing + step - 1) / step) * REPAIR_STEP_TIME + TICKS_PER_SECOND);
}


static bool Can_Reach(TechnoClass const * techno, BuildingClass const * depot)
{
	if (techno->What_Am_I() == RTTI_AIRCRAFT) return(true);
	MZoneType zone = techno->Techno_Type_Class()->MZone;
	return(Map[techno->Center_Coord()].Zones[zone] == Map[depot->Center_Coord()].Zones[zone]);
}


/*
**	Which of its own depots is this vehicle trying to enter, if any?
*/
static BuildingClass * Depot_Of(UnitClass const * unit)
{
	if (unit->Mission != MISSION_ENTER && unit->MissionQueue != MISSION_ENTER) return(NULL);
	if (unit->MissionQueue != MISSION_NONE && unit->MissionQueue != MISSION_ENTER) return(NULL);

	BuildingClass * depot = NULL;
	if (unit->In_Radio_Contact()) {
		if (unit->Contact_With_Whom()->What_Am_I() != RTTI_BUILDING) return(NULL);
		depot = (BuildingClass *)unit->Contact_With_Whom();
	} else if (As_Techno(unit->NavCom) != NULL) {
		depot = As_Building(unit->NavCom);
	} else {
		depot = As_Building(unit->ArchiveTarget);
	}
	if (Is_Working_Depot(depot) && depot->House == unit->House) return(depot);
	return(NULL);
}


static bool Is_Home_Pad(BuildingClass const * building, AircraftClass const * aircraft)
{
	return(building != NULL && building->House == aircraft->House &&
		(*building == STRUCT_HELIPAD || *building == STRUCT_AIRSTRIP));
}


/*
**	Is this aircraft on the ground with nothing to do?
*/
static bool Is_Parked(AircraftClass const * aircraft)
{
	if (!aircraft->Is_Landed()) return(false);
	if (Target_Legal(aircraft->NavCom)) return(false);

	MissionType order = Current_Order(aircraft);
	return(order == MISSION_GUARD || order == MISSION_GUARD_AREA || order == MISSION_SLEEP || order == MISSION_NONE);
}


/*
**	Is it parked at (or next to) its own helipad or airstrip?
*/
static bool Is_Parked_At_Home(AircraftClass const * aircraft)
{
	if (!Is_Parked(aircraft)) return(false);

	if (Is_Home_Pad(Map[aircraft->Center_Coord()].Cell_Building(), aircraft)) return(true);
	if (aircraft->Class->IsFixedWing) return(false);

	for (int index = 0; index < Buildings.Count(); index++) {
		BuildingClass const * building = Buildings.Ptr(index);
		if (building != NULL && !building->IsInLimbo && Is_Home_Pad(building, aircraft) && aircraft->Distance(building) < NEAR_PAD_DISTANCE) {
			return(true);
		}
	}
	return(false);
}


/*
**	Is this aircraft in the air and on its way home to land?
*/
static bool Is_Heading_Home(AircraftClass const * aircraft)
{
	if (!aircraft->Is_Cruising() || aircraft->IsTethered) return(false);
	if (Current_Order(aircraft) != MISSION_ENTER) return(false);

	TechnoClass const * contact = aircraft->In_Radio_Contact() ? aircraft->Contact_With_Whom() : As_Techno(aircraft->NavCom);
	return(contact != NULL && contact->What_Am_I() == RTTI_BUILDING && Is_Home_Pad((BuildingClass const *)contact, aircraft));
}


/*
**	Can this aircraft be sent to a depot right now without disturbing anything? One that nobody gave
**	an order to must have come home by itself. If the player landed it somewhere, it stays there.
*/
static bool Is_Aircraft_Ready(AircraftClass const * aircraft, bool isauto)
{
	return((isauto ? Is_Parked_At_Home(aircraft) : Is_Parked(aircraft)) || Is_Heading_Home(aircraft));
}


/*
**	Has an aircraft been called to this depot that has not made radio contact yet?
*/
static bool Is_Reserved(BuildingClass const * depot)
{
	for (size_t index = 0; index < Tickets.size(); index++) {
		if (Tickets[index].IsCalled && Tickets[index].Depot == depot->As_Target()) return(true);
	}
	return(false);
}


static bool Is_Pad_Free(BuildingClass const * depot)
{
	if (depot->In_Radio_Contact() || Is_Reserved(depot)) return(false);

	/*
	**	A vehicle that is already driving off will be gone by the time the next one gets here.
	*/
	TechnoClass const * occupant = Pad_Occupant(depot);
	return(occupant == NULL || (occupant->What_Am_I() == RTTI_UNIT && ((UnitClass const *)occupant)->IsDriving));
}


/***********************************************************************************************
**	Picks who should use this depot next, out of those that are ready to use it now. Everything
**	is weighed in seconds: time spent waiting, plus up to 20 for damage, less the time it will
**	take to get there. Waiting time keeps growing, so nobody is passed over for ever.
*/
static DepotTicketType * Best_Candidate(BuildingClass const * depot)
{
	DepotTicketType * best = NULL;
	int bestscore = 0;

	for (size_t index = 0; index < Tickets.size(); index++) {
		DepotTicketType & ticket = Tickets[index];
		TechnoClass const * techno = As_Techno(ticket.Who);

		if (techno == NULL || techno->House != depot->House) continue;
		if (ticket.ReadyFrame == 0 || ticket.IsCalled || Frame < ticket.NextTry) continue;
		if (techno->In_Radio_Contact() && techno->Contact_With_Whom()->What_Am_I() == RTTI_BUILDING &&
			*((BuildingClass const *)techno->Contact_With_Whom()) == STRUCT_REPAIR) continue;

		/*
		**	Vehicles, and aircraft that were individually told to use one certain depot, only
		**	want the depot they are queued for. Any other aircraft will take whatever is free.
		*/
		bool anydepot = techno->What_Am_I() == RTTI_AIRCRAFT && (ticket.IsAuto || ticket.IsGroup);
		if (!anydepot && ticket.Depot != depot->As_Target()) continue;

		int score = (int)((Frame - ticket.ReadyFrame) / TICKS_PER_SECOND);
		score += (100 - Health_Percent(techno)) / 5;
		score -= Travel_Time(techno, depot) / TICKS_PER_SECOND;

		if (best == NULL || score > bestscore) {
			best = &ticket;
			bestscore = score;
		}
	}
	return(best);
}


/***********************************************************************************************
**	Hands the pad to the holder of this ticket.
*/
static void Give_Pad(DepotTicketType & ticket, BuildingClass * depot)
{
	TechnoClass * techno = As_Techno(ticket.Who);

	ticket.Depot = depot->As_Target();
	ticket.CallFrame = Frame;
	ticket.CallDistance = techno->Distance(depot);

	if (techno->What_Am_I() == RTTI_AIRCRAFT) {
		AircraftClass * aircraft = (AircraftClass *)techno;

		/*
		**	One that is still in the air gives up its landing slot here. One on the ground does so
		**	by itself once it has taken off. Radio contact with the depot follows in Mission_Enter(),
		**	so until then the ticket holds the pad for it.
		*/
		if (aircraft->Height > 0) {
			aircraft->Transmit_Message(RADIO_OVER_OUT);
			aircraft->Status = 0;
		}
		aircraft->Assign_Target(TARGET_NONE);
		aircraft->Assign_Destination(depot->As_Target());
		aircraft->Assign_Mission(MISSION_ENTER);
		ticket.IsCalled = true;
		Log("aircraft called", techno, depot);
		return;
	}

	UnitClass * unit = (UnitClass *)techno;
	if (unit->Transmit_Message(RADIO_HELLO, depot) == RADIO_ROGER) {
		/*
		**	Radio contact is all that ties it to the depot from here on. If the archive target was
		**	left set, it would line up again after the repair.
		*/
		unit->ArchiveTarget = TARGET_NONE;
		unit->Path[0] = FACING_NONE;		// The old path treated the depot as an obstacle.
		unit->Transmit_Message(RADIO_DOCKING);
		Log("vehicle given pad", techno, depot);
	} else {
		ticket.NextTry = Frame + RETRY_DELAY;
	}
}


/*
**	Takes an object that has nothing to repair out of the queue and leaves it where it is.
*/
static void Release(TechnoClass * techno)
{
	Log("nothing to repair, released", techno, NULL);

	if (techno->What_Am_I() == RTTI_UNIT) {
		UnitClass * unit = (UnitClass *)techno;
		unit->Transmit_Message(RADIO_OVER_OUT);
		unit->ArchiveTarget = TARGET_NONE;
		unit->Assign_Destination(TARGET_NONE);
		unit->Enter_Idle_Mode();
	} else {
		AircraftClass * aircraft = (AircraftClass *)techno;
		if (Current_Order(aircraft) == MISSION_ENTER && aircraft->Is_Cruising()) {
			aircraft->Transmit_Message(RADIO_OVER_OUT);
			aircraft->Assign_Destination(TARGET_NONE);
			aircraft->Enter_Idle_Mode();
		}
	}
}


static BuildingClass * Nearest_Depot(TechnoClass const * techno, std::vector<BuildingClass *> const & depots)
{
	BuildingClass * best = NULL;
	for (size_t d = 0; d < depots.size(); d++) {
		if (Can_Reach(techno, depots[d]) && (best == NULL || techno->Distance(depots[d]) < techno->Distance(best))) {
			best = depots[d];
		}
	}
	return(best);
}


/***********************************************************************************************
**	Brings the tickets in line with what this house's units and aircraft are doing.
*/
static void Update_Tickets(HouseClass * house, std::vector<BuildingClass *> const & depots)
{
	int index;

	for (index = 0; index < Units.Count(); index++) {
		UnitClass * unit = Units.Ptr(index);
		if (unit == NULL || (HouseClass *)unit->House != house) continue;

		DepotTicketType * ticket = Find_Ticket(unit->As_Target());
		BuildingClass * depot = unit->IsInLimbo ? NULL : Depot_Of(unit);

		/*
		**	It stopped trying although it still needs to be repaired. An order from the player would
		**	have removed the ticket, so something else happened: the depot it was waiting for is gone,
		**	or it took the last corner too wide and rolled right across the pad. Line up again.
		*/
		TechnoClass const * contact = unit->Contact_With_Whom();
		bool idle = contact == NULL || (contact->What_Am_I() == RTTI_BUILDING &&
			*((BuildingClass const *)contact) == STRUCT_REPAIR && !Is_On_Pad(unit, (BuildingClass const *)contact));

		if (depot == NULL && ticket != NULL && !unit->IsInLimbo && !unit->IsDriving && Needs_Service(unit) && idle) {
			unit->Transmit_Message(RADIO_OVER_OUT);
			depot = As_Building(ticket->Depot);
			if (!Is_Working_Depot(depot) || !Can_Reach(unit, depot)) depot = Nearest_Depot(unit, depots);
			if (depot != NULL) {
				Log("vehicle lines up again", unit, depot);
				ticket->ReadyFrame = 0;
				ticket->NextTry = Frame + TICKS_PER_SECOND;
				unit->Assign_Mission(MISSION_ENTER);
				unit->Assign_Destination(depot->As_Target());
			}
		}

		if (depot == NULL) {
			if (unit->IsInLimbo || !unit->IsDriving || !Needs_Service(unit)) Drop_Ticket(unit->As_Target());
			continue;
		}

		if (ticket == NULL) ticket = &New_Ticket(unit->As_Target(), depot->As_Target());
		ticket->Depot = depot->As_Target();

		/*
		**	One that was sent on its own is let in even if it is undamaged, because that is how a
		**	vehicle gets sold. In a group it would only be in the way.
		*/
		if (ticket->IsGroup && !Needs_Service(unit) && Frame - ticket->OrderFrame > GROUP_WINDOW && !Is_On_Pad(unit, depot)) {
			Release(unit);
			Drop_Ticket(unit->As_Target());
			continue;
		}

		bool close = unit->Distance(depot) <= READY_DISTANCE;
		if (ticket->ReadyFrame == 0 && (!Target_Legal(unit->NavCom) || close)) {
			ticket->ReadyFrame = Frame;
		}

		/*
		**	Wait a few cells away. If everybody drove right up to the depot they would box in the
		**	vehicle that is on it.
		*/
		if (close && !unit->In_Radio_Contact() && As_Building(unit->NavCom) == depot && !Is_Pad_Free(depot)) {
			unit->Assign_Destination(TARGET_NONE);
		}
	}

	for (index = 0; index < Aircraft.Count(); index++) {
		AircraftClass * aircraft = Aircraft.Ptr(index);
		if (aircraft == NULL || (HouseClass *)aircraft->House != house) continue;

		DepotTicketType * ticket = Find_Ticket(aircraft->As_Target());

		if (aircraft->IsInLimbo || aircraft->IsALoaner) {
			if (ticket != NULL) Drop_Ticket(aircraft->As_Target());
			continue;
		}

		/*
		**	Damaged aircraft that have come home queue up without being told to.
		*/
		if (ticket == NULL) {
			if (Rule.AircraftAutoRepairHealth > 0 &&
				Health_Percent(aircraft) <= Rule.AircraftAutoRepairHealth &&
				Needs_Service(aircraft) &&
				!aircraft->Team.Is_Valid() &&
				!aircraft->Is_Something_Attached() &&
				house->Available_Money() >= AIR_MIN_CREDITS &&
				Is_Aircraft_Ready(aircraft, true)) {

				ticket = &New_Ticket(aircraft->As_Target(), TARGET_NONE);
				ticket->IsAuto = true;
				ticket->ReadyFrame = Frame;
				Log("aircraft queued automatically", aircraft, NULL);
			}
			continue;
		}

		BuildingClass * contact = NULL;
		if (aircraft->In_Radio_Contact() && aircraft->Contact_With_Whom()->What_Am_I() == RTTI_BUILDING) {
			contact = (BuildingClass *)aircraft->Contact_With_Whom();
		}
		bool docked = contact != NULL && *contact == STRUCT_REPAIR;

		/*
		**	A lone undamaged aircraft may be on its way to be sold, so only stop caring about it
		**	when it is finished with the depot.
		*/
		if (!Needs_Service(aircraft) && (ticket->IsGroup || ticket->IsAuto || (!docked && !ticket->IsCalled))) {
			if (ticket->IsGroup && Frame - ticket->OrderFrame <= GROUP_WINDOW) continue;
			bool enroute = ticket->IsCalled || docked;
			if (enroute && Map[aircraft->Center_Coord()].Cell_Building() != contact) Release(aircraft);
			Drop_Ticket(aircraft->As_Target());
			continue;
		}

		if (ticket->IsCalled) {
			if (docked) {
				ticket->IsCalled = false;
			} else if (Current_Order(aircraft) != MISSION_ENTER || Frame - ticket->CallFrame > AIR_CALL_TIME) {
				ticket->IsCalled = false;
				ticket->NextTry = Frame + RETRY_DELAY;
				Log("aircraft did not make it, will retry", aircraft, NULL);
			}
			continue;
		}

		/*
		**	Keep its place in the queue while it is on its way home, but do not call it until it
		**	can be sent without interrupting anything.
		*/
		if (docked) {
			ticket->ReadyFrame = 0;
		} else if (!Is_Aircraft_Ready(aircraft, ticket->IsAuto)) {
			ticket->ReadyFrame = 0;
		} else if (ticket->ReadyFrame == 0) {
			ticket->ReadyFrame = Frame;
		}
	}

	/*
	**	Drop tickets whose owner no longer exists.
	*/
	for (int t = (int)Tickets.size() - 1; t >= 0; t--) {
		TechnoClass const * techno = As_Techno(Tickets[t].Who);
		if (techno == NULL || !techno->IsActive || techno->Strength <= 0) {
			Tickets.erase(Tickets.begin() + t);
		}
	}
}


/***********************************************************************************************
**	Makes a way out for a vehicle that is done but boxed in on the pad. Without a rally point,
**	repaired vehicles stop right next to the depot. The depot is shaped like a plus sign whose arms
**	are solid to a vehicle that is no longer in radio contact, so the only ways out are the four
**	diagonals, and four vehicles are enough to seal it off. Nobody is moved while one is open.
*/
static void Open_Way_Out(BuildingClass const * depot, UnitClass * unit)
{
	CELL pad = Coord_Cell(depot->Center_Coord());

	for (int face = FACING_NE; face < FACING_COUNT; face += 2) {
		CELL cell = Adjacent_Cell(pad, (FacingType)face);
		if (Map.In_Radar(cell) && unit->Can_Enter_Cell(cell, FACING_NONE) == MOVE_OK) {

			/*
			**	It may have its mind set on one that is blocked. Point it to this one unless it is
			**	already turning toward its exit.
			*/
			if (unit->Path[0] == FACING_NONE && !unit->IsRotating) {
				unit->Assign_Mission(MISSION_MOVE);
				unit->Assign_Destination(::As_Target(cell));
			}
			return;
		}
	}

	for (int index = 0; index < Units.Count(); index++) {
		UnitClass * other = Units.Ptr(index);
		if (other == NULL || other == unit || other->IsInLimbo || other->House != unit->House) continue;
		if (other->Distance(depot) > BOX_DISTANCE || other->In_Radio_Contact()) continue;
		if (Target_Legal(other->NavCom) || Target_Legal(other->TarCom) || other->IsDriving) continue;

		MissionType order = Current_Order(other);
		if (order != MISSION_ENTER && order != MISSION_GUARD && order != MISSION_GUARD_AREA && order != MISSION_SLEEP) continue;

		COORDINATE coord = Coord_Move(depot->Center_Coord(), Direction256(depot->Center_Coord(), other->Center_Coord()), CLEAR_DISTANCE);
		CELL cell = Coord_Cell(coord);
		if (!Map.In_Radar(cell)) continue;
		cell = Map.Nearby_Location(cell, other->Class->Speed, Map[other->Center_Coord()].Zones[other->Class->MZone], other->Class->MZone);
		if (cell == 0) continue;

		Log("asked to make room", other, depot);
		if (order != MISSION_ENTER) other->Assign_Mission(MISSION_MOVE);
		other->Assign_Destination(::As_Target(cell));
	}
}


/***********************************************************************************************
**	Deals with whoever is using the depot, or is in the way of others using it.
*/
static void Manage_Pad(BuildingClass * depot)
{
	if (depot->In_Radio_Contact()) {
		TechnoClass * holder = depot->Contact_With_Whom();
		if (holder->House != depot->House) return;
		if (holder->What_Am_I() != RTTI_UNIT && holder->What_Am_I() != RTTI_AIRCRAFT) return;

		if (!Is_On_Pad(holder, depot)) {

			/*
			**	It was given something else to do. A vehicle goes to sleep as soon as it reaches the
			**	edge of the depot, a moment before it is on the pad.
			*/
			MissionType order = Current_Order(holder);
			if (order != MISSION_ENTER && order != MISSION_SLEEP && order != MISSION_NONE) {
				holder->Transmit_Message(RADIO_OVER_OUT);
				return;
			}

			/*
			**	It has the pad but cannot get to it. Let someone else try if anyone is ready.
			*/
			DepotTicketType * ticket = Find_Ticket(holder->As_Target());
			if (holder->What_Am_I() == RTTI_UNIT && ticket != NULL && Frame - ticket->CallFrame > STALL_TIME) {
				int distance = holder->Distance(depot);
				if (distance > ticket->CallDistance - CELL_LEPTON_W/2 && Best_Candidate(depot) != NULL) {
					Log("vehicle could not reach pad, passed over", holder, depot);
					holder->Transmit_Message(RADIO_OVER_OUT);
					holder->ArchiveTarget = depot->As_Target();
					holder->Assign_Mission(MISSION_ENTER);
					((UnitClass *)holder)->Assign_Destination(TARGET_NONE);
					ticket->NextTry = Frame + RETRY_DELAY;
				} else {
					ticket->CallFrame = Frame;
					ticket->CallDistance = distance;
				}
			}
			return;
		}

		/*
		**	At the edge of the pad, but another vehicle that wants to be repaired is already on it.
		**	Neither of them could ever move, so let that one go first.
		*/
		TechnoClass * occupant = Pad_Occupant(depot);
		if (occupant != NULL && occupant != holder && occupant->What_Am_I() == RTTI_UNIT && holder->What_Am_I() == RTTI_UNIT &&
			!((UnitClass *)occupant)->IsDriving && !occupant->In_Radio_Contact() && Needs_Service(occupant)) {

			DepotTicketType * ticket = Find_Ticket(occupant->As_Target());
			if (ticket != NULL) {
				holder->Transmit_Message(RADIO_OVER_OUT);
				holder->ArchiveTarget = depot->As_Target();
				holder->Assign_Mission(MISSION_ENTER);
				((UnitClass *)holder)->Assign_Destination(TARGET_NONE);
				Give_Pad(*ticket, depot);
				return;
			}
		}

		/*
		**	On the pad with nothing left to repair while others are waiting.
		*/
		if (!Needs_Service(holder) && !Target_Legal(((FootClass *)holder)->NavCom) && Best_Candidate(depot) != NULL) {
			Log("finished, making room", holder, depot);
			if (holder->What_Am_I() == RTTI_AIRCRAFT) {
				Depot_Queue_Send_Home((AircraftClass *)holder);
			} else {
				depot->Transmit_Message(RADIO_RUN_AWAY);
			}
			depot->Transmit_Message(RADIO_OVER_OUT);
		}
		return;
	}

	/*
	**	Somebody left behind on the pad: a repaired vehicle that found its way out blocked, or a
	**	plane whose airstrip was taken in the meantime. Keep trying.
	*/
	TechnoClass * squatter = Pad_Occupant(depot);
	if (squatter == NULL || squatter->House != depot->House || !squatter->Is_Foot()) return;
	if (squatter->What_Am_I() == RTTI_UNIT && !((UnitClass *)squatter)->IsDriving && !Needs_Service(squatter)) {
		Open_Way_Out(depot, (UnitClass *)squatter);
	}
	if (Target_Legal(((FootClass *)squatter)->NavCom)) return;

	if (squatter->What_Am_I() == RTTI_AIRCRAFT) {
		AircraftClass * aircraft = (AircraftClass *)squatter;
		if (aircraft->Is_Landed() && Current_Order(aircraft) != MISSION_ENTER) {
			Depot_Queue_Send_Home(aircraft);
		}
	} else if (Best_Candidate(depot) != NULL) {
		DepotTicketType * ticket = Find_Ticket(squatter->As_Target());
		if (ticket != NULL && Needs_Service(squatter)) {
			if (Frame >= ticket->NextTry) Give_Pad(*ticket, depot);
		} else if (squatter->What_Am_I() != RTTI_UNIT || !((UnitClass *)squatter)->DoSmarterRunAway()) {
			squatter->Scatter(0, true, true);
		}
	}
}


/***********************************************************************************************
**	Spreads vehicles that were ordered in as a group over all of the depots they can reach. The
**	ones that will arrive first choose first, and each goes where its repair would start the
**	soonest. A vehicle that was sent on its own stays with the depot the player picked.
**
**	The order must not depend on which depot each one is headed for at the moment, or two vehicles
**	could keep trading places.
*/
static void Spread_Out(std::vector<BuildingClass *> const & depots)
{
	if (depots.size() < 2) return;

	/*
	**	Work out when each depot will be done with whoever has it now.
	*/
	std::vector<int> freeat(depots.size(), 0);
	size_t d;
	for (d = 0; d < depots.size(); d++) {
		TechnoClass const * holder = depots[d]->In_Radio_Contact() ? depots[d]->Contact_With_Whom() : Pad_Occupant(depots[d]);
		if (holder != NULL) {
			freeat[d] = Repair_Time(holder) + (Is_On_Pad(holder, depots[d]) ? 0 : Travel_Time(holder, depots[d]));
		} else if (Is_Reserved(depots[d])) {
			freeat[d] = AIR_CALL_TIME;
		}
	}

	std::vector<UnitClass *> waiting;
	for (size_t index = 0; index < Tickets.size(); index++) {
		TechnoClass * techno = As_Techno(Tickets[index].Who);
		if (techno == NULL || techno->What_Am_I() != RTTI_UNIT || techno->House != depots[0]->House) continue;
		if (techno->In_Radio_Contact()) continue;

		/*
		**	Wait until all orders of a group are in and the undamaged ones have been sent away.
		*/
		if (Tickets[index].IsGroup && Frame - Tickets[index].OrderFrame <= GROUP_WINDOW) return;
		waiting.push_back((UnitClass *)techno);
	}

	while (!waiting.empty()) {
		size_t next = 0;
		int nexttime = 0;
		size_t index;
		for (index = 0; index < waiting.size(); index++) {
			int time = Travel_Time(waiting[index], depots[0]);
			for (d = 1; d < depots.size(); d++) time = min(time, Travel_Time(waiting[index], depots[d]));
			if (index == 0 || time < nexttime) {
				next = index;
				nexttime = time;
			}
		}

		UnitClass * unit = waiting[next];
		waiting.erase(waiting.begin() + next);
		DepotTicketType * ticket = Find_Ticket(unit->As_Target());

		int current = -1;
		int best = -1;
		int beststart = 0;
		int currentstart = 0;
		for (d = 0; d < depots.size(); d++) {
			bool iscurrent = depots[d]->As_Target() == ticket->Depot;
			if (!iscurrent && !Can_Reach(unit, depots[d])) continue;

			int start = max(Travel_Time(unit, depots[d]), freeat[d]);
			if (iscurrent) {
				current = (int)d;
				currentstart = start;
			}
			if (best == -1 || start < beststart) {
				best = (int)d;
				beststart = start;
			}
		}
		if (best == -1) continue;

		int choice = best;
		if (current != -1 && (!ticket->IsGroup || Frame < ticket->NextSwitch || currentstart - beststart < SWITCH_GAIN)) choice = current;

		if (choice != current && ticket->IsGroup) {
			Log("vehicle sent to another depot", unit, depots[choice]);
			ticket->Depot = depots[choice]->As_Target();
			ticket->ReadyFrame = 0;
			ticket->NextSwitch = Frame + SWITCH_DELAY;
			unit->Assign_Destination(ticket->Depot);
		}
		freeat[choice] = max(Travel_Time(unit, depots[choice]), freeat[choice]) + Repair_Time(unit);
	}
}


/***********************************************************************************************
**	Public interface.
*/
bool Depot_Queue_Manages(BuildingClass const * depot, TechnoClass const * techno)
{
	return(Rule.SmartDepotQueueEnabled &&
		depot != NULL && techno != NULL &&
		*depot == STRUCT_REPAIR &&
		depot->House == techno->House &&
		techno->House->IsHuman);
}


bool Depot_Queue_Send_Home(AircraftClass * aircraft)
{
	if (aircraft->DoSmarterRunAway()) return(true);

	/*
	**	Only a plane without a free airstrip gets here. It has to stay, because it would crash if
	**	it took off with nowhere to land. Manage_Pad() keeps trying to send it home.
	*/
	return(false);
}


void Depot_Queue_Forget(TechnoClass const * techno)
{
	Drop_Ticket(techno->As_Target());
}


void Depot_Queue_Clear(void)
{
	Tickets.clear();
	LastFrame = 0;
}


bool Depot_Queue_Player_Order(TechnoClass * techno, MissionType & mission, TARGET destination)
{
	if (!Rule.SmartDepotQueueEnabled || !techno->House->IsHuman) return(false);
	if (techno->What_Am_I() != RTTI_UNIT && techno->What_Am_I() != RTTI_AIRCRAFT) return(false);

	BuildingClass * depot = As_Building(destination);
	if ((mission != MISSION_ENTER && mission != MISSION_MOVE) ||
		!Depot_Queue_Manages(depot, techno) || !Is_Working_Depot(depot)) {

		Drop_Ticket(techno->As_Target());
		return(false);
	}

	/*
	**	Told to go where it already is. Leave it alone rather than have it lose its place.
	*/
	if (techno->In_Radio_Contact() && techno->Contact_With_Whom() == depot && Is_On_Pad(techno, depot)) return(true);

	/*
	**	Clicking the same depot again does not cost anybody their place in the queue.
	*/
	DepotTicketType * old = Find_Ticket(techno->As_Target());

	/*
	**	An aircraft that is already on its way to a depot just carries on.
	*/
	if (old != NULL && techno->What_Am_I() == RTTI_AIRCRAFT && (old->IsCalled || (techno->In_Radio_Contact() &&
		techno->Contact_With_Whom()->As_Target() == old->Depot))) {

		old->IsAuto = false;
		old->OrderFrame = Frame;
		return(true);
	}
	long ready = (old != NULL && old->Depot == destination) ? old->ReadyFrame : 0;

	DepotTicketType & ticket = New_Ticket(techno->As_Target(), destination);
	ticket.OrderFrame = Frame;
	ticket.ReadyFrame = ready;

	/*
	**	Orders given to a whole selection arrive as separate orders at nearly the same moment.
	*/
	for (size_t index = 0; index < Tickets.size(); index++) {
		DepotTicketType & other = Tickets[index];
		if (other.Who != ticket.Who && other.OrderFrame != 0 && Frame - other.OrderFrame <= GROUP_WINDOW) {
			TechnoClass const * who = As_Techno(other.Who);
			if (who != NULL && who->House == techno->House) {
				other.IsGroup = true;
				ticket.IsGroup = true;
			}
		}
	}

	/*
	**	A mixed selection can turn the order into a plain move. For a vehicle that means the same.
	*/
	if (techno->What_Am_I() == RTTI_UNIT) {
		mission = MISSION_ENTER;
		return(false);
	}

	AircraftClass * aircraft = (AircraftClass *)techno;
	mission = MISSION_ENTER;

	if (Is_Pad_Free(depot) && Best_Candidate(depot) == NULL) {
		ticket.IsCalled = true;
		ticket.CallFrame = Frame;
		Log("aircraft ordered in", aircraft, depot);
		return(false);
	}

	/*
	**	The depot is busy. Wait at home, where it is out of the way and can rearm, and go over when
	**	it is called. A plane with no free airstrip carries on with what it was doing instead,
	**	because it would leave the battle for good if it was told to land.
	*/
	Log("depot busy, aircraft will wait at home", aircraft, depot);
	if (aircraft->Is_Cruising() && !Is_Heading_Home(aircraft)) {
		if (!aircraft->Class->IsFixedWing || aircraft->Find_Docking_Bay(aircraft->Class->Building, false) != NULL) {
			aircraft->ResetAttackMove(0);
			aircraft->Clear_Navigation_List();
			aircraft->Clear_Memorized_Navigation_List();
			aircraft->Transmit_Message(RADIO_OVER_OUT);
			aircraft->Assign_Target(TARGET_NONE);
			aircraft->Assign_Destination(TARGET_NONE);
			aircraft->Enter_Idle_Mode();
		}
	}
	return(true);
}


void Depot_Queue_AI(HouseClass * house)
{
	if (!Rule.SmartDepotQueueEnabled || !house->IsHuman) return;

	/*
	**	A new game has started if time went backwards.
	*/
	if (Frame < LastFrame) Depot_Queue_Clear();
	LastFrame = Frame;

	if ((Frame + house->Class->House) % DISPATCH_RATE != 0) return;

	std::vector<BuildingClass *> depots;
	int index;
	for (index = 0; index < Buildings.Count(); index++) {
		BuildingClass * building = Buildings.Ptr(index);
		if (building != NULL && building->House == house && Is_Working_Depot(building)) {
			depots.push_back(building);
		}
	}
	if (depots.empty()) return;

	Update_Tickets(house, depots);
	if (Tickets.empty()) {
		for (size_t d = 0; d < depots.size(); d++) Manage_Pad(depots[d]);
		return;
	}
	Spread_Out(depots);

	for (size_t d = 0; d < depots.size(); d++) {
		Manage_Pad(depots[d]);
		if (Is_Pad_Free(depots[d])) {
			DepotTicketType * ticket = Best_Candidate(depots[d]);
			if (ticket != NULL) Give_Pad(*ticket, depots[d]);
		}
	}
}
