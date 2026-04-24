#include "General.h"
#include "engine.h"
#include "engine_da.h"
#include "engine_common.h"
#include "engine_obj.h"
#include "da.h"
#include "da_settings.h"
#include "EssentialsPlayerDataClass.h"
#include "EssentialsEventClass.h"
#include "EssentialsUtils.h"
#include "da_vehicleownership.h"
#include "scripts.h"
#include "da_vehicle.h"

// ============================================================
// STRUCTS & GLOBAL STORAGE
// ============================================================

#define MAX_PRESET_LEN              128
#define MAX_WEAPONS                 32
#define MAX_PLAYERS                 128
#define CUSTOM_EVENT_SPECTATOR_UNLOCK 19823

struct SavedWeapon
{
    char Preset[MAX_PRESET_LEN];
    bool IsSelected;
};

struct SavedCharacter
{
    char        Preset[MAX_PRESET_LEN];
    SavedWeapon Weapons[MAX_WEAPONS];
    int         WeaponCount;
    Vector3     Position;
    float       Health;
    float       Shield;
    float       MaxSpeed;
    int         LockedVehicleId;
    bool        Valid;
};

static SavedCharacter g_SavedPlayers[MAX_PLAYERS];
static DynamicVectorClass<int> g_LockedVehicles;
static DynamicVectorClass<int> g_LockedVehicleOwners;


// ============================================================
// Helpers
// ============================================================

static void Unlock_Vehicle(int vid)
{
    int idx = g_LockedVehicles.ID(vid);
    if (idx != -1)
    {
        g_LockedVehicles.DeleteObj(vid);
        g_LockedVehicleOwners.Delete(idx);
        GameObject *veh = Commands->Find_Object(vid);
        if (veh)
            Commands->Send_Custom_Event(NULL, veh,
                CUSTOM_EVENT_SPECTATOR_UNLOCK, 0, 0.0f);
    }
}

static void Clear_Player_Save(int id)
{
    if (id < 0 || id >= MAX_PLAYERS) return;
    if (g_SavedPlayers[id].LockedVehicleId != 0)
        Unlock_Vehicle(g_SavedPlayers[id].LockedVehicleId);
    memset(&g_SavedPlayers[id], 0, sizeof(SavedCharacter));
}


// ============================================================
// EssentialsLockVehicle
// Attached to a vehicle when its driver enters spectate.
// Removes itself when sent CUSTOM_EVENT_SPECTATOR_UNLOCK.
// Cleans up the locked lists if vehicle is destroyed first.
// ============================================================

class EssentialsLockVehicle : public ScriptImpClass
{
    void Created(GameObject *obj) override { }

    void Custom(GameObject *obj, int type, int param,
        GameObject *sender) override
    {
        if (type == CUSTOM_EVENT_SPECTATOR_UNLOCK)
            Destroy_Script();
    }

    void Destroyed(GameObject *obj) override
    {
        int vid = Commands->Get_ID(obj);
        int idx = g_LockedVehicles.ID(vid);
        if (idx != -1)
        {
            g_LockedVehicles.DeleteObj(vid);
            g_LockedVehicleOwners.Delete(idx);
        }
    }
};

ScriptRegistrant<EssentialsLockVehicle>
    EssentialsLockVehicle_Registrant("EssentialsLockVehicle", "");


// ============================================================
// EssentialsVehicleLockManager
// Blocks entry and damage on locked vehicles.
// Handles player leave and level load cleanup.
// ============================================================

class EssentialsVehicleLockManager : public DAEventClass
{
public:
    EssentialsVehicleLockManager()
    {
        Register_Event(DAEvent::VEHICLEENTRYREQUEST);
        Register_Event(DAEvent::PLAYERLEAVE);
        Register_Event(DAEvent::TEAMCHANGE);
        Register_Event(DAEvent::LEVELLOADED);
        Register_Object_Event(
            DAObjectEvent::DAMAGERECEIVEDREQUEST,
            DAObjectEvent::VEHICLE, 0);
    }

    bool Vehicle_Entry_Request_Event(
        VehicleGameObj *Vehicle, cPlayer *Player, int &Seat) override
    {
        int vid = Commands->Get_ID(Vehicle);
        int idx = g_LockedVehicles.ID(vid);
        if (idx != -1)
        {
            if (g_LockedVehicleOwners[idx] == Player->Get_Id())
            {
                // Original driver returning via PT - unlock
                Unlock_Vehicle(vid);
                return true;
            }
            DA::Page_Player(Player, "This vehicle is locked.");
            return false;
        }
        return true;
    }

    void Player_Leave_Event(cPlayer *Player) override
    {
        // Clean up save slot and locked vehicle if player
        // disconnects while being spectated
        int id = Player->Get_Id();
        if (id >= 0 && id < MAX_PLAYERS &&
            g_SavedPlayers[id].Valid)
        {
            Clear_Player_Save(id);
        }
    }

    void Team_Change_Event(cPlayer *Player) override
    {
        // Only act if the player is genuinely still spectating.
        // Set_Object_Type during spectate exit also triggers this
        // event - we must ignore that case or it clears the save
        // and unlocks the vehicle before restore has finished.
        EssentialsPlayerDataClass *Data =
    EssentialsEventClass::Instance->Get_Player_Data(Player);
if (!Data || !Data->Get_IsSpectating()) return;

        int id = Player->Get_Id();
        if (id >= 0 && id < MAX_PLAYERS &&
            g_SavedPlayers[id].Valid)
        {
            Clear_Player_Save(id);
        }
    }

    void Level_Loaded_Event() override
    {
        // Clear all saves and locked vehicles on map change
        for (int i = 0; i < MAX_PLAYERS; i++)
            memset(&g_SavedPlayers[i], 0, sizeof(SavedCharacter));

        g_LockedVehicles.Delete_All();
        g_LockedVehicleOwners.Delete_All();
    }

    bool Damage_Request_Event(DamageableGameObj *Victim,
        ArmedGameObj *Damager, float &Damage,
        unsigned int &Warhead, float Scale,
        DADamageType::Type Type) override
    {
        if (Victim && g_LockedVehicles.ID(
            Commands->Get_ID(Victim)) != -1)
        {
            Damage = 0.0f;
            return false;
        }
        return true;
    }
};

static EssentialsVehicleLockManager EssentialsVehicleLockManagerInstance;


// ============================================================
// Make_Spectator
// ============================================================

bool Make_Spectator(cPlayer* Player)
{
    SoldierGameObj *Soldier = Player->Get_GameObj();

    if (Get_Object_Type(Soldier) != -4)
    {
        // Handle vehicle - lock if driver, eject all occupants
        // before locking so no passenger gets trapped inside.
        if (Soldier->Get_Vehicle())
        {
            VehicleGameObj *Vehicle = Soldier->Get_Vehicle();

            if (Vehicle->Get_Occupant(0) == Soldier)
            {
                // Eject all passengers (seats 1+) first so they
                // are not stranded in a locked vehicle. Collect
                // them into a local array before ejecting because
                // Exit_Vehicle modifies occupant state in-place.
                int seatCount = Vehicle->Get_Definition().Get_Seat_Count();
                SoldierGameObj *passengers[16];
                int passengerCount = 0;

                for (int seat = 1; seat < seatCount &&
                     passengerCount < 16; seat++)
                {
                    SoldierGameObj *occ = Vehicle->Get_Occupant(seat);
                    if (occ)
                        passengers[passengerCount++] = occ;
                }

                for (int i = 0; i < passengerCount; i++)
                    Exit_Vehicle(passengers[i]);

                // Now safe to lock - no passengers remain.
                int vid = Commands->Get_ID(Vehicle);
                g_LockedVehicles.Add(vid);
                g_LockedVehicleOwners.Add(Player->Get_Id());

                int pid = Player->Get_Id();
                if (pid >= 0 && pid < MAX_PLAYERS)
                    g_SavedPlayers[pid].LockedVehicleId = vid;

                Attach_Script_Once(Vehicle,
                    "EssentialsLockVehicle", "");
            }

            // Eject the spectating driver last.
            Exit_Vehicle(Soldier);
        }

        if (!Get_Fly_Mode(Soldier))
            Toggle_Fly_Mode(Soldier);

        Commands->Set_Model(Soldier, "NULL");
        Commands->Clear_Weapons(Soldier);
        Commands->Disable_All_Collisions(Soldier);
        Commands->Set_Is_Visible(Soldier, false);
        Commands->Set_Is_Rendered(Soldier, false);

        Attach_Script_Once(Soldier, "KAK_Prevent_Kill", "");
        Disarm_All_C4_Beacons(Get_Player_ID(Soldier));
        Set_Object_Type(Soldier, -4);
        Lock_Soldier_Collision_Group(Soldier, UNCOLLIDEABLE_GROUP);

        Soldier->Set_Max_Speed(
            EssentialsEventClass::Instance->SpectateSpeed);

        for (SLNode<cPlayer>* z = Get_Player_List()->Head();
            z; z = z->Next())
        {
            cPlayer *p = z->Data();
            if (p->Is_Active())
            {
                if (p->Get_Id() == Get_Player_ID(Soldier))
                {
                    Update_Network_Object_Player(Soldier, p->Get_Id());
                }
                else
                {
                    bool isPending = Soldier->Is_Delete_Pending();
                    Soldier->Set_Is_Delete_Pending(true);
                    Update_Network_Object_Player(Soldier, p->Get_Id());
                    Soldier->Set_Is_Delete_Pending(isPending);
                }
            }
        }
        Soldier->Clear_Object_Dirty_Bits();
        return true;
    }
    return false;
}


// ============================================================
// Set_IsSpectating
// ============================================================

bool EssentialsPlayerDataClass::Set_IsSpectating(bool value)
{
    IsSpectating = value;
    if (!IsSpectating)
    {
        SoldierGameObj *Soldier = Get_Owner()->Get_GameObj();
        if (!Soldier) return false;

        int id = Get_Owner()->Get_Id();
        if (id < 0 || id >= MAX_PLAYERS) return false;

        SavedCharacter &save = g_SavedPlayers[id];
        if (!save.Valid)
        {
            // No save - just destroy so they go to PT normally
            Commands->Destroy_Object(Soldier);
            DA::Page_Player(Get_Owner(), "You are no longer spectating.");
            return true;
        }

        // Copy and clear save BEFORE any restore calls
        SavedCharacter local = save;
        memset(&save, 0, sizeof(SavedCharacter));

        // --- Undo all spectator changes on the existing soldier ---

        // Restore object type to team
        Set_Object_Type(Soldier, Get_Owner()->Get_Player_Type());

        // Restore collision group
        Unlock_Soldier_Collision_Group(Soldier);

        // Re-enable collisions
        Commands->Enable_Collisions(Soldier);

        // Restore visibility
        Commands->Set_Is_Visible(Soldier, true);
        Commands->Set_Is_Rendered(Soldier, true);

        // Disable fly mode if it was enabled for spectating
        if (Get_Fly_Mode(Soldier))
            Toggle_Fly_Mode(Soldier);

        // Restore character preset (also restores model)
        ::Change_Character(Soldier, local.Preset);

        // Restore max speed
        Soldier->Set_Max_Speed(local.MaxSpeed);

        // Restore health and shield
        Commands->Set_Health(Soldier, local.Health);
        Commands->Set_Shield_Strength(Soldier, local.Shield);

        // Restore weapons
        WeaponBagClass *bag = Soldier->Get_Weapon_Bag();
        if (bag)
        {
            bag->Clear_Weapons();
            const char *selectedPreset = nullptr;

            for (int i = 0; i < local.WeaponCount; i++)
            {
                SavedWeapon &sw = local.Weapons[i];
                if (sw.Preset[0] == '\0') continue;

                Grant_Weapon(Soldier, sw.Preset, true, 0, true);

                if (sw.IsSelected) selectedPreset = sw.Preset;
            }

            if (selectedPreset)
                bag->Select_Weapon_Name(selectedPreset);
        }

        // Restore position or put back in vehicle
        bool needsPositionRestore = false;
        if (local.LockedVehicleId != 0)
        {
            GameObject *veh =
                Commands->Find_Object(local.LockedVehicleId);
            if (veh)
            {
                Unlock_Vehicle(local.LockedVehicleId);
                Force_Vehicle_Entry(Soldier, veh->As_VehicleGameObj());
            }
            else
            {
                Unlock_Vehicle(local.LockedVehicleId);
                needsPositionRestore = true;
            }
        }
        else
        {
            needsPositionRestore = true;
        }

        // Update network visibility for all players
        for (SLNode<cPlayer> *z = Get_Player_List()->Head();
            z; z = z->Next())
        {
            cPlayer *p = z->Data();
            if (p->Is_Active())
                Update_Network_Object_Player(Soldier, p->Get_Id());
        }
        Soldier->Clear_Object_Dirty_Bits();

        // Set position last - after network update and all other
        // operations so nothing can nudge the soldier afterwards.
        if (needsPositionRestore)
            Commands->Set_Position(Soldier, local.Position);

        DA::Page_Player(Get_Owner(), "You are no longer spectating.");
    }
    else
    {
        SoldierGameObj *Soldier = Get_Owner()->Get_GameObj();
        int id = Get_Owner()->Get_Id();

        if (id >= 0 && id < MAX_PLAYERS && Soldier)
        {
            SavedCharacter &save = g_SavedPlayers[id];
            memset(&save, 0, sizeof(SavedCharacter));

            // Save position, health, shield and speed
            save.Position = Commands->Get_Position(Soldier);
            save.Health   = Commands->Get_Health(Soldier);
            save.Shield   = Commands->Get_Shield_Strength(Soldier);
            save.MaxSpeed = Soldier->Get_Max_Speed();

            // Save character preset
            const char *preset = Commands->Get_Preset_Name(Soldier);
            if (preset && preset[0] != '\0')
                strncpy(save.Preset, preset, MAX_PRESET_LEN - 1);

            // Save weapons with full ammo info
            WeaponBagClass *bag = Soldier->Get_Weapon_Bag();
            if (bag && bag->Get_Count() > 0)
            {
			     WeaponClass *selected = bag->Get_Weapon();
                int count = bag->Get_Count() > MAX_WEAPONS
                    ? MAX_WEAPONS : bag->Get_Count();

                for (int i = 0; i < count; i++)
                {
                    WeaponClass *w = bag->Peek_Weapon(i);
                    if (!w || !w->Get_Definition()) continue;
                    strncpy(save.Weapons[i].Preset,
                        w->Get_Definition()->Get_Name(),
                        MAX_PRESET_LEN - 1);
                    save.Weapons[i].IsSelected = (w == selected);
                }
                save.WeaponCount = count;
            }

            save.Valid = true;
        }

        // Enter spectate - vehicle locking handled inside Make_Spectator
        IsSpectating = Make_Spectator(Get_Owner());
        if (IsSpectating)
        {
            DA::Page_Player(Get_Owner(), "You are now spectating.");
        }
        else
        {
            // Make_Spectator failed - clear the save we just wrote
            Clear_Player_Save(Get_Owner()->Get_Id());
            IsSpectating = false;
        }
    }
    return true;
}
