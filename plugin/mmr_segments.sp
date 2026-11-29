// mmr_segments - exact checkpoint boundaries for MMR1R
//
// Only the server knows exactly which command a checkpoint save/teleport happened
// after, so this plugin tells MMR1R. No recording, playback or teleports of its own.
//
//  - relays shavit save / tele / del / restart with the last command the server ran,
//    to data/mmr/events.txt
//  - restarts the run on the command MMR1R marks (impulse 237 / 238) so frame 0 is
//    always the start zone
//  - makes slowed-timescale (TAS) takes replay exactly at 1x
//
// MMR1R reads the file from the game folder, so the server has to run on the same PC.

#include <sourcemod>
#include <shavit>

#pragma semicolon 1
#pragma newdecls required

#define MMR_IMPULSE_REC   237   // must match MMR1R
#define MMR_IMPULSE_PLAY  238
#define MMR_IMPULSE_END   239   // the recording or replay just stopped

public Plugin myinfo =
{
	name = "mmr_segments",
	author = "MMR1R",
	description = "Exact shavit checkpoint boundaries for MMR1R recordings",
	version = "1.1",
	url = ""
};

int  g_iLastRunCmd[MAXPLAYERS + 1];   // last usercmd the server fully simulated
char g_sEventFile[PLATFORM_MAX_PATH];
bool g_bStoodDown;

// Each checkpoint's m_nOldButtons is saved and put back on teleport. shavit restores
// duck state but not old buttons, so a key held into a teleport could press differently
// in the replay. Numbering matches shavit: saves go at count + 1, overflow drops #1
// without a delete forward.
ArrayList g_aCpOldButtons[MAXPLAYERS + 1];

// Timescale (TAS). shavit slows you down by freezing most commands (MOVETYPE_NONE)
// and running the rest as full-speed ticks. Drop the frozen ones and you get a normal
// speed run, which is what MMR1R does on replay. This side:
//  - relays every frozen command ("frz")
//  - makes frozen commands a real no-op while recording (last buttons/angles, no
//    movement, frametime 0)
//  - gives real ticks full-speed lagged movement before any movement hook runs, so
//    rngfix sees the same thing it would at 1x
// Nothing here changes the timescale for a replay: play it at 1x or it drifts.
bool  g_bTasGuard[MAXPLAYERS + 1];        // recording: frozen commands neutralised and relayed
bool  g_bWasFrozen[MAXPLAYERS + 1];       // the command being run is a frozen one
int   g_iHeldButtons[MAXPLAYERS + 1];     // last real tick's inputs, held across frozen ones
float g_fHeldAngles[MAXPLAYERS + 1][3];
int   g_iFrzBase[MAXPLAYERS + 1];         // pending relay: first command, bit mask, span
int   g_iFrzMask[MAXPLAYERS + 1];
int   g_iFrzLen[MAXPLAYERS + 1];

public void OnPluginStart()
{
	char dir[PLATFORM_MAX_PATH];
	BuildPath(Path_SM, dir, sizeof(dir), "data/mmr");

	if (!DirExists(dir))
	{
		CreateDirectory(dir, 511);
	}

	BuildPath(Path_SM, g_sEventFile, sizeof(g_sEventFile), "data/mmr/events.txt");
	DeleteFile(g_sEventFile);   // MMR1R notices the shrink and rereads from 0

	CreateTimer(0.1, Timer_FlushFrozen, _, TIMER_REPEAT);
}

// mmr.smx does the same thing, two of them would double every line. Checked every map.
void CheckStandDown()
{
	bool mmr = (FindPluginByFile("mmr.smx") != null);

	if (mmr != g_bStoodDown)
	{
		g_bStoodDown = mmr;
		LogMessage(mmr ? "mmr.smx is loaded and already provides this -- mmr_segments is idle."
		               : "mmr.smx is gone -- mmr_segments is relaying again.");
	}
}

public void OnAllPluginsLoaded()
{
	CheckStandDown();
}

public void OnMapStart()
{
	CheckStandDown();
}

public void OnClientPutInServer(int client)
{
	g_iLastRunCmd[client] = 0;
	g_bTasGuard[client] = false;
	g_bWasFrozen[client] = false;
	g_iFrzLen[client] = 0;
	delete g_aCpOldButtons[client];
}

public void OnClientDisconnect(int client)
{
	g_bTasGuard[client] = false;
	g_iFrzLen[client] = 0;
	delete g_aCpOldButtons[client];
}

// One line per shavit action: "<client> <kind> <afterCmd> <index> <flag>".
void EmitEvent(int client, const char[] kind, int index, int flag)
{
	if (g_bStoodDown || client < 1 || client > MaxClients || !IsClientInGame(client) || IsFakeClient(client))
	{
		return;
	}

	FlushFrozen(client);   // keep the file in command order

	File f = OpenFile(g_sEventFile, "a");

	if (f == null)
	{
		return;
	}

	f.WriteLine("%d %s %d %d %d", client, kind, g_iLastRunCmd[client], index, flag);
	delete f;
}

// Frozen commands, batched: "<client> frz <firstCmd> <mask> <span>", bit i set when
// firstCmd + i was frozen. 30 per line keeps the mask positive.
void MarkFrozen(int client, int cmd)
{
	if (g_iFrzLen[client] > 0 && (cmd < g_iFrzBase[client] || cmd - g_iFrzBase[client] >= 30))
	{
		FlushFrozen(client);
	}

	if (g_iFrzLen[client] == 0)
	{
		g_iFrzBase[client] = cmd;
		g_iFrzMask[client] = 0;
	}

	int bit = cmd - g_iFrzBase[client];
	g_iFrzMask[client] |= (1 << bit);

	if (bit + 1 > g_iFrzLen[client])
	{
		g_iFrzLen[client] = bit + 1;
	}
}

void FlushFrozen(int client)
{
	if (g_iFrzLen[client] == 0)
	{
		return;
	}

	File f = OpenFile(g_sEventFile, "a");

	if (f != null)
	{
		f.WriteLine("%d frz %d %d %d", client, g_iFrzBase[client], g_iFrzMask[client], g_iFrzLen[client]);
		delete f;
	}

	g_iFrzLen[client] = 0;
}

public Action Timer_FlushFrozen(Handle timer)
{
	for (int i = 1; i <= MaxClients; i++)
	{
		if (g_iFrzLen[i] > 0 && IsClientInGame(i))
		{
			FlushFrozen(i);
		}
	}

	return Plugin_Continue;
}

// Exactly shavit's own test (DHook_ProcessMovementPre), asked before the command runs.
bool IsTasFrozen(int client)
{
	return Shavit_GetClientTimescale(client) != 1.0
		&& !Shavit_ShouldProcessFrame(client)
		&& GetEntityMoveType(client) != MOVETYPE_NOCLIP;
}

void TasGuardBegin(int client, int buttons, const float angles[3])
{
	g_bTasGuard[client] = true;
	g_iHeldButtons[client] = buttons;
	g_fHeldAngles[client][0] = angles[0];
	g_fHeldAngles[client][1] = angles[1];
	g_fHeldAngles[client][2] = angles[2];
}

void TasGuardEnd(int client)
{
	FlushFrozen(client);
	g_bTasGuard[client] = false;
	g_bWasFrozen[client] = false;
}

// shavit runs these before any command of the frame, so g_iLastRunCmd is the boundary.
public Action Shavit_OnSave(int client, int index, bool overflow, bool duplicate)
{
	EmitEvent(client, "save", index, overflow ? 1 : 0);

	if (g_aCpOldButtons[client] == null)
	{
		g_aCpOldButtons[client] = new ArrayList();
	}

	ArrayList m = g_aCpOldButtons[client];

	if (overflow && m.Length > 0)
	{
		m.Erase(0);
	}

	int want = (index > 1) ? index - 1 : 0;

	while (m.Length > want)
	{
		m.Erase(m.Length - 1);
	}

	while (m.Length < want)
	{
		m.Push(-1);
	}

	m.Push(IsClientInGame(client) ? GetEntProp(client, Prop_Data, "m_nOldButtons") : -1);
	return Plugin_Continue;
}

public Action Shavit_OnTeleport(int client, int index, int target)
{
	// Someone else's checkpoint is not one of this recording's, whatever its number.
	bool own = (target == client || target == 0);
	EmitEvent(client, "tele", own ? index : 0, 0);

	ArrayList m = g_aCpOldButtons[client];

	if (own && g_bTasGuard[client] && m != null && index >= 1 && index <= m.Length)
	{
		int ob = m.Get(index - 1);

		if (ob != -1)
		{
			SetEntProp(client, Prop_Data, "m_nOldButtons", ob);
		}
	}

	return Plugin_Continue;
}

public Action Shavit_OnDelete(int client, int index, bool cleared)
{
	EmitEvent(client, "del", index, cleared ? 1 : 0);

	ArrayList m = g_aCpOldButtons[client];

	if (m != null)
	{
		if (cleared)
		{
			m.Clear();
		}
		else if (index >= 1 && index <= m.Length)
		{
			m.Erase(index - 1);
		}
	}

	return Plugin_Continue;
}

public void Shavit_OnRestart(int client, int track)
{
	EmitEvent(client, "restart", 0, 0);
}

// Only reported. MMR1R ends the take at the finish so the !r after doesn't land in it.
public void Shavit_OnFinish(int client, int style, float time, int jumps, int strafes, float sync, int track, float oldtime, float perfs, float avgvel, float maxvel, int timestamp)
{
	EmitEvent(client, "finish", track, 0);
}

// Restart BEFORE the marked command runs, so the recording and every replay start from
// the start zone. No chat; a blocked restart only goes to the server log.
void HandleMarker(int client, int which, int buttons, const float angles[3])
{
	if (which == MMR_IMPULSE_END)
	{
		TasGuardEnd(client);
		return;
	}

	// Always answered. Flag 1 = run didn't restart (dead, spectating, shavit said no).
	bool alive = IsPlayerAlive(client);
	bool restarted = alive && Shavit_RestartTimer(client, Shavit_GetClientTrack(client), true);
	EmitEvent(client, "start", which, restarted ? 0 : 1);

	if (!alive)
	{
		return;
	}

	if (!restarted)
	{
		LogMessage("shavit blocked the restart for %N -- this %s starts where they stand.",
			client, (which == MMR_IMPULSE_REC) ? "recording" : "replay");
	}

	if (which == MMR_IMPULSE_REC)
	{
		TasGuardBegin(client, buttons, angles);
	}
	else
	{
		TasGuardEnd(client);
	}
}

public Action OnPlayerRunCmd(int client, int &buttons, int &impulse, float vel[3], float angles[3], int &weapon, int &subtype, int &cmdnum, int &tickcount, int &seed, int mouse[2])
{
	if (g_bStoodDown || IsFakeClient(client))
	{
		return Plugin_Continue;
	}

	Action result = Plugin_Continue;

	if (impulse == MMR_IMPULSE_REC || impulse == MMR_IMPULSE_PLAY || impulse == MMR_IMPULSE_END)
	{
		int which = impulse;
		impulse = 0;   // ours; the engine never sees it
		result = Plugin_Changed;
		HandleMarker(client, which, buttons, angles);
	}

	g_bWasFrozen[client] = false;

	if (!g_bTasGuard[client] || !IsPlayerAlive(client))
	{
		return result;
	}

	if (IsTasFrozen(client))
	{
		g_bWasFrozen[client] = true;

		buttons = g_iHeldButtons[client];
		angles[0] = g_fHeldAngles[client][0];
		angles[1] = g_fHeldAngles[client][1];
		angles[2] = g_fHeldAngles[client][2];
		vel[0] = 0.0;
		vel[1] = 0.0;
		vel[2] = 0.0;
		impulse = 0;
		weapon = 0;
		mouse[0] = 0;
		mouse[1] = 0;

		// Set MOVETYPE_NONE now so movement hooks before shavit's see a frozen player too.
		// shavit's post hook restores it.
		SetEntityMoveType(client, MOVETYPE_NONE);
		SetEntPropFloat(client, Prop_Data, "m_flLaggedMovementValue", 0.0);

		MarkFrozen(client, cmdnum);
		return Plugin_Changed;
	}

	if (Shavit_GetClientTimescale(client) != 1.0 && GetEntityMoveType(client) != MOVETYPE_NOCLIP)
	{
		Shavit_UpdateLaggedMovement(client, false);   // what shavit's hook will set anyway
	}

	return result;
}

public void OnPlayerRunCmdPost(int client, int buttons, int impulse, const float vel[3], const float angles[3], int weapon, int subtype, int cmdnum, int tickcount, int seed, const int mouse[2])
{
	if (cmdnum != 0)
	{
		g_iLastRunCmd[client] = cmdnum;
	}

	// The inputs this real tick ran with; the frozen commands after it hold these.
	if (g_bTasGuard[client] && !g_bWasFrozen[client])
	{
		g_iHeldButtons[client] = buttons;
		g_fHeldAngles[client][0] = angles[0];
		g_fHeldAngles[client][1] = angles[1];
		g_fHeldAngles[client][2] = angles[2];
	}
}
