#ifndef DEPOTQ_H
#define DEPOTQ_H

/*
**	Smart service depot queue (AI-Boost). See DEPOTQ.CPP for how it works.
*/

/*
**	Does the smart queue decide who may use this depot on behalf of this object?
*/
bool Depot_Queue_Manages(BuildingClass const * depot, TechnoClass const * techno);

/*
**	Called for every player order before it is carried out. May turn the mission into
**	MISSION_ENTER. Returns true if the order has been fully dealt with here.
*/
bool Depot_Queue_Player_Order(TechnoClass * techno, MissionType & mission, TARGET destination);

/*
**	Takes an object out of the queue, because the player told it to stop.
*/
void Depot_Queue_Forget(TechnoClass const * techno);

/*
**	Sends a repaired aircraft away from the depot. Returns false if it has to stay put.
*/
bool Depot_Queue_Send_Home(AircraftClass * aircraft);

/*
**	Runs the queue for one house. Called every game frame.
*/
void Depot_Queue_AI(HouseClass * house);

/*
**	Forgets everything. Called when a scenario is cleared or a saved game is loaded.
*/
void Depot_Queue_Clear(void);

#endif
