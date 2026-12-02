// Host map sync. The game only sends a multiplayer client the buildings near its player (and keeps them once sent),
// so a client's own scan sees a ring of factory around wherever it has been. Instead the host, which has every
// building, sends its map: its records once, then each change as it queues it. The client swaps the host's type,
// paint and pattern numbers for its own, and from then on draws that, ignoring its own buildings coming and going.
//
// Only a listen-server host has a map to send. A dedicated server has no Atlas subsystem, so it never answers, and the
// client keeps drawing what it has.
//
// All of it goes over reliable RPCs on the player controller's channel, which drops the client when too many wait for
// an ack. So a client gets at most one message a tick, and only while its connection has room.

#include "AtlasSubsystem.h"

#include "AtlasRemoteCall.h"
#include "AtlasTypes.h"
#include "Engine/ActorChannel.h"
#include "Engine/NetConnection.h"
#include "Engine/World.h"
#include "FactoryAtlas.h"
#include "FGPlayerController.h"
#include "Misc/Compression.h"

using namespace Atlas;

namespace AtlasMirrorDetail
{
	// Records or changes per message. Packed they stay well under the engine's 64 KB for one RPC.
	constexpr int32 MaxPerMessage = 2048;
	constexpr int32 MaxTypesPerMessage = 128;
	// Reliable bunches waiting for an ack on the controller's channel. The engine drops the client at 256.
	constexpr int32 MaxOutRec = 48;
	// A client's paint refresh is honoured no more often than this.
	constexpr double RefreshSeconds = 30.0;
	// Changes held for a copy that hasn't been applied yet before it is pushed through.
	constexpr int32 MaxBuffered = 200000;

	// Each of a record's four floats holds an integer under 2^24. They go as byte planes, every record's low byte,
	// then every middle byte and so on, which zlib packs far better than whole records. Changes add a plane of flags.
	void Pack(TConstArrayView<FVector4f> Records, const uint8* Flags, TArray<uint8>& Out)
	{
		const int32 N = Records.Num();
		const int32 Planes = Flags ? 13 : 12;
		TArray<uint8> Raw;
		Raw.SetNumUninitialized(N * Planes);
		for (int32 i = 0; i < N; i++)
		{
			const FVector4f& R = Records[i];
			const float Fields[4] = { R.X, R.Y, R.Z, R.W };
			for (int32 f = 0; f < 4; f++)
			{
				const uint32 V = uint32(FMath::Max(Fields[f], 0.f));
				Raw[(f * 3 + 0) * N + i] = uint8(V);
				Raw[(f * 3 + 1) * N + i] = uint8(V >> 8);
				Raw[(f * 3 + 2) * N + i] = uint8(V >> 16);
			}
			if (Flags)
			{
				Raw[12 * N + i] = Flags[i];
			}
		}

		// The first byte says whether the rest is compressed.
		if (Raw.Num() > 0)
		{
			const int32 Bound = FCompression::CompressMemoryBound(NAME_Zlib, Raw.Num());
			Out.SetNumUninitialized(1 + Bound);
			int32 Size = Bound;
			if (FCompression::CompressMemory(NAME_Zlib, Out.GetData() + 1, Size, Raw.GetData(), Raw.Num()) && Size < Raw.Num())
			{
				Out[0] = 1;
				Out.SetNum(1 + Size);
				return;
			}
		}
		Out.SetNumUninitialized(1 + Raw.Num());
		Out[0] = 0;
		if (Raw.Num() > 0)
		{
			FMemory::Memcpy(Out.GetData() + 1, Raw.GetData(), Raw.Num());
		}
	}

	bool Unpack(const TArray<uint8>& Data, int32 Count, bool bFlags, TArray<FVector4f>& OutRecords, TArray<uint8>& OutFlags)
	{
		if (Count < 0 || Count > MaxPerMessage || Data.IsEmpty())
		{
			return false;
		}
		const int32 N = Count;
		const int32 RawSize = N * (bFlags ? 13 : 12);
		TArray<uint8> Raw;
		Raw.SetNumUninitialized(RawSize);
		if (Data[0] == 1)
		{
			if (RawSize == 0 || !FCompression::UncompressMemory(NAME_Zlib, Raw.GetData(), RawSize, Data.GetData() + 1, Data.Num() - 1))
			{
				return false;
			}
		}
		else if (Data[0] == 0 && Data.Num() - 1 == RawSize)
		{
			if (RawSize > 0)
			{
				FMemory::Memcpy(Raw.GetData(), Data.GetData() + 1, RawSize);
			}
		}
		else
		{
			return false;
		}

		OutRecords.SetNumUninitialized(N);
		OutFlags.SetNumZeroed(bFlags ? N : 0);
		for (int32 i = 0; i < N; i++)
		{
			float Fields[4];
			for (int32 f = 0; f < 4; f++)
			{
				const uint32 V = uint32(Raw[(f * 3 + 0) * N + i]) | (uint32(Raw[(f * 3 + 1) * N + i]) << 8) | (uint32(Raw[(f * 3 + 2) * N + i]) << 16);
				Fields[f] = float(V);
			}
			OutRecords[i] = FVector4f(Fields[0], Fields[1], Fields[2], Fields[3]);
			if (bFlags)
			{
				OutFlags[i] = Raw[12 * N + i];
			}
		}
		return true;
	}

	/** Whether the client's connection has room for another message now. */
	bool CanSend(UAtlasRemoteCallObject* Rco)
	{
		APlayerController* Controller = Rco->GetOwnerPlayerController();
		UNetConnection* Connection = Controller ? Controller->GetNetConnection() : nullptr;
		if (!Connection || !Connection->IsNetReady())
		{
			return false;
		}
		const UActorChannel* Channel = Connection->FindActorChannelRef(TWeakObjectPtr<AActor>(Controller));
		return !Channel || Channel->NumOutRec < MaxOutRec;
	}
}

void UAtlasSubsystem::QueueOp(const FVector4f& Record, bool bAdd)
{
	PendingOps.Add({ Record, bAdd });
	if (!MirrorClients.IsEmpty())
	{
		MirrorOutbox.Add({ Record, bAdd });
	}
}

// Host

void UAtlasSubsystem::AddMirrorClient(UAtlasRemoteCallObject* Client, bool bRefresh)
{
	using namespace AtlasMirrorDetail;

	UWorld* World = GetWorld();
	if (!Client || !World || World->GetNetMode() == NM_Client)
	{
		return;
	}
	FMirrorClient* Found = MirrorClients.FindByPredicate([Client](const FMirrorClient& Each) { return Each.Rco.Get() == Client; });
	if (!Found)
	{
		MirrorClients.AddDefaulted_GetRef().Rco = Client;
		UE_LOG(LogFactoryAtlas, Display, TEXT("Map sync: %s asked for the map"), *GetNameSafe(Client->GetOwnerPlayerController()));
	}
	else if (bRefresh)
	{
		// A rescan picks up repaints, and the client gets a copy once it is done. Already fresh: a copy straight away.
		const double Now = FPlatformTime::Seconds();
		if (Now - LastScanSeconds < RefreshSeconds)
		{
			Found->bNeedsSnapshot = true;
		}
		else if (Now - LastMirrorRefreshSeconds > RefreshSeconds)
		{
			LastMirrorRefreshSeconds = Now;
			bWantsRescan = true;
			Found->bRefreshAsked = true;
		}
	}
	else
	{
		Found->bNeedsSnapshot = true; // Asked again, so it has lost its copy
	}

	if (!MirrorTicker.IsValid())
	{
		MirrorTicker = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateWeakLambda(this, [this](float)
		{
			return TickMirror();
		}));
	}
}

void UAtlasSubsystem::SendMirrorTables(FMirrorClient& Client)
{
	using namespace AtlasMirrorDetail;

	UAtlasRemoteCallObject* Rco = Client.Rco.Get();
	while (Client.TypesSent < Types.Num())
	{
		const int32 N = FMath::Min(Types.Num() - Client.TypesSent, MaxTypesPerMessage);
		TArray<FString> Paths;
		Paths.Reserve(N);
		for (int32 i = 0; i < N; i++)
		{
			const UClass* Class = Types[Client.TypesSent + i].Class;
			Paths.Add(Class ? Class->GetPathName() : FString());
		}
		Rco->Client_MapTypes(Client.TypesSent, Paths);
		Client.TypesSent += N;
	}
	if (Client.PaintsSent < PaintColors.Num())
	{
		Rco->Client_MapPaints(Client.PaintsSent, TArray<FColor>(PaintColors.GetData() + Client.PaintsSent, PaintColors.Num() - Client.PaintsSent));
		Client.PaintsSent = PaintColors.Num();
	}
	if (Client.PatternsSent < PatternCellsUsed)
	{
		TArray<FAtlasMirrorPattern> Cells;
		for (const auto& Pair : PatternCells)
		{
			if (Pair.Value > Client.PatternsSent && Pair.Key.Key)
			{
				FAtlasMirrorPattern& Pattern = Cells.AddDefaulted_GetRef();
				Pattern.Desc = Pair.Key.Key->GetPathName();
				Pattern.Turns = Pair.Key.Value;
				Pattern.Cell = Pair.Value;
			}
		}
		Rco->Client_MapPatterns(Cells);
		Client.PatternsSent = PatternCellsUsed;
	}
}

bool UAtlasSubsystem::TickMirror()
{
	using namespace AtlasMirrorDetail;

	MirrorClients.RemoveAll([](const FMirrorClient& Each) { return !Each.Rco.IsValid(); });
	if (MirrorClients.IsEmpty())
	{
		MirrorOutbox.Reset();
		MirrorTicker.Reset();
		return false;
	}

	// The host's own map may be closed, but the clients draw from it: keep it scanned and its changes applied.
	if (ScanState.bActive)
	{
		StepScan(ScanStepSeconds);
	}
	else if ((!bScanned || bWantsRescan) && !bJobActive)
	{
		StartScan();
		StepScan(ScanStepSeconds);
	}
	Pump(false);

	const auto FillQueues = [this]()
	{
		if (MirrorOutbox.IsEmpty())
		{
			return;
		}
		for (FMirrorClient& Client : MirrorClients)
		{
			if (Client.bLive)
			{
				Client.Ops.Append(MirrorOutbox);
			}
		}
		MirrorOutbox.Reset();
	};
	FillQueues();

	// A copy is the grid as it stands plus the changes still queued for it, which the client gets next. Everything
	// queued before this went to the clients that were already live, so a new one gets none of it twice.
	const bool bSettled = bScanned && !bJobActive && !ScanState.bActive && !bWantsRescan;
	if (bSettled && MirrorClients.ContainsByPredicate([](const FMirrorClient& Each) { return Each.bNeedsSnapshot; }))
	{
		TSharedRef<TArray<FVector4f>> Snapshot = MakeShared<TArray<FVector4f>>();
		Snapshot->Reserve(int32(FMath::Min<int64>(Grid->Total, MAX_int32)));
		for (const TArray<FVector4f>& Cell : Grid->Cells)
		{
			Snapshot->Append(Cell);
		}
		TArray<int32> Counts;
		Counts.Reserve(Types.Num());
		for (const FType& Type : Types)
		{
			Counts.Add(Type.Count);
		}
		for (FMirrorClient& Client : MirrorClients)
		{
			if (!Client.bNeedsSnapshot)
			{
				continue;
			}
			Client.bNeedsSnapshot = false;
			Client.bLive = true;
			Client.Snapshot = Snapshot;
			Client.NextRecord = 0;
			Client.Ops = PendingOps;
			Client.OpsHead = 0;
			Client.CountsSent = Counts;
			Client.Serial = ++MirrorSerial;
			SendMirrorTables(Client);
			Client.Rco->Client_MapBegin(Client.Serial, Counts);
			UE_LOG(LogFactoryAtlas, Display, TEXT("Map sync: sending %d records to %s"), Snapshot->Num(), *GetNameSafe(Client.Rco->GetOwnerPlayerController()));
		}
	}

	TArray<FVector4f> Records;
	TArray<uint8> Flags;
	TArray<uint8> Packed;
	for (FMirrorClient& Client : MirrorClients)
	{
		UAtlasRemoteCallObject* Rco = Client.Rco.Get();
		if (!Client.bLive || !CanSend(Rco))
		{
			continue;
		}
		SendMirrorTables(Client);

		// Changes first, so building goes on showing while a copy is still on its way.
		if (Client.OpsHead < Client.Ops.Num())
		{
			const int32 N = FMath::Min(Client.Ops.Num() - Client.OpsHead, MaxPerMessage);
			Records.Reset(N);
			Flags.Reset(N);
			for (int32 i = 0; i < N; i++)
			{
				const FOp& Op = Client.Ops[Client.OpsHead + i];
				Records.Add(Op.Record);
				Flags.Add(Op.bAdd ? 1 : 0);
			}
			Client.OpsHead += N;
			if (Client.OpsHead >= Client.Ops.Num())
			{
				Client.Ops.Reset();
				Client.OpsHead = 0;
			}

			TArray<FIntPoint> Counts;
			Client.CountsSent.SetNumZeroed(Types.Num());
			for (int32 i = 0; i < Types.Num(); i++)
			{
				if (Client.CountsSent[i] != Types[i].Count)
				{
					Client.CountsSent[i] = Types[i].Count;
					Counts.Add(FIntPoint(i, Types[i].Count));
				}
			}
			Pack(Records, Flags.GetData(), Packed);
			Rco->Client_MapOps(Packed, N, Counts);
		}
		else if (Client.Snapshot.IsValid())
		{
			const TArray<FVector4f>& Snapshot = *Client.Snapshot;
			if (Client.NextRecord < Snapshot.Num())
			{
				const int32 N = FMath::Min(Snapshot.Num() - Client.NextRecord, MaxPerMessage);
				Pack(TConstArrayView<FVector4f>(Snapshot.GetData() + Client.NextRecord, N), nullptr, Packed);
				Rco->Client_MapChunk(Client.Serial, Packed, N);
				Client.NextRecord += N;
			}
			if (Client.NextRecord >= Snapshot.Num())
			{
				Rco->Client_MapEnd(Client.Serial);
				Client.Snapshot.Reset();
				UE_LOG(LogFactoryAtlas, Display, TEXT("Map sync: %s has the map"), *GetNameSafe(Rco->GetOwnerPlayerController()));
			}
		}
	}
	return true;
}

// Client

void UAtlasSubsystem::RequestMirror(bool bRefresh)
{
	using namespace AtlasMirrorDetail;

	UWorld* World = GetWorld();
	if (!World || World->GetNetMode() != NM_Client)
	{
		return;
	}
	const double Now = FPlatformTime::Seconds();
	if (bRefresh ? Now - Mirror.LastAskSeconds < RefreshSeconds : Mirror.bRequested)
	{
		return;
	}
	// Not there until the game has replicated it, so this is tried again on the next paint.
	if (UAtlasRemoteCallObject* Host = HostCalls())
	{
		Host->Server_RequestMap(bRefresh);
		Mirror.bRequested = true;
		Mirror.LastAskSeconds = Now;
		UE_LOG(LogFactoryAtlas, Display, TEXT("Map sync: asked the host for %s"), bRefresh ? TEXT("a fresh map") : TEXT("its map"));
	}
}

void UAtlasSubsystem::OnMirrorTypes(int32 First, const TArray<FString>& Paths)
{
	if (First < 0 || First + Paths.Num() > MaxTypes)
	{
		return;
	}
	while (Mirror.TypeMap.Num() < First + Paths.Num())
	{
		Mirror.TypeMap.Add(INDEX_NONE);
	}
	for (int32 i = 0; i < Paths.Num(); i++)
	{
		int32& Mapped = Mirror.TypeMap[First + i];
		if (Paths[i].IsEmpty())
		{
			Mapped = First + i == OverflowType ? OverflowType : INDEX_NONE;
			continue;
		}
		UClass* Class = FindObject<UClass>(nullptr, *Paths[i]);
		if (!Class)
		{
			Class = LoadObject<UClass>(nullptr, *Paths[i], nullptr, LOAD_NoWarn | LOAD_Quiet);
		}
		Mapped = Class ? TypeFor(Class) : INDEX_NONE;
		if (!Class)
		{
			UE_LOG(LogFactoryAtlas, Warning, TEXT("Map sync: the host has buildings of %s, which this game doesn't, so they aren't drawn"), *Paths[i]);
		}
	}
}

void UAtlasSubsystem::OnMirrorPaints(int32 First, const TArray<FColor>& Colors)
{
	if (First < 0 || First + Colors.Num() > MaxPaints)
	{
		return;
	}
	while (Mirror.PaintMap.Num() < First + Colors.Num())
	{
		Mirror.PaintMap.Add(0);
	}
	for (int32 i = 0; i < Colors.Num(); i++)
	{
		Mirror.PaintMap[First + i] = First + i == 0 ? 0 : PaintIndexFor(Colors[i]); // 0 is unpainted on both sides
	}
}

void UAtlasSubsystem::OnMirrorPatterns(const TArray<FAtlasMirrorPattern>& Cells)
{
	for (const FAtlasMirrorPattern& Pattern : Cells)
	{
		if (Pattern.Cell <= 0 || Pattern.Cell >= MaxPatternCells)
		{
			continue;
		}
		while (Mirror.PatternMap.Num() <= Pattern.Cell)
		{
			Mirror.PatternMap.Add(0);
		}
		UClass* Desc = FindObject<UClass>(nullptr, *Pattern.Desc);
		if (!Desc)
		{
			Desc = LoadObject<UClass>(nullptr, *Pattern.Desc, nullptr, LOAD_NoWarn | LOAD_Quiet);
		}
		Mirror.PatternMap[Pattern.Cell] = PatternCellForKey(Desc, Pattern.Turns);
	}
}

bool UAtlasSubsystem::RemapMirrored(FVector4f& Record) const
{
	const FDecoded Decoded(Record);
	int32 Type = Decoded.Type;
	int32 Paint = Decoded.Paint;
	if (Type < OverflowType)
	{
		if (!Mirror.TypeMap.IsValidIndex(Type) || Mirror.TypeMap[Type] == INDEX_NONE)
		{
			return false;
		}
		Type = Mirror.TypeMap[Type];
		Paint = Mirror.PaintMap.IsValidIndex(Paint) ? Mirror.PaintMap[Paint] : 0;
	}
	else if (Type == PatternType)
	{
		Paint = Mirror.PatternMap.IsValidIndex(Paint) ? Mirror.PatternMap[Paint] : 0;
	}
	Record = Encode(Decoded.X, Decoded.Y, Decoded.Z, Decoded.HalfX, Decoded.HalfY, Decoded.Angle, Type, Paint);
	return true;
}

void UAtlasSubsystem::OnMirrorBegin(int32 Serial, const TArray<int32>& Counts)
{
	Mirror.Serial = Serial;
	Mirror.Fresh = MakeShared<FGrid>();
	Mirror.bAssembling = true;
	Mirror.bReady = false;
	Mirror.Buffered.Reset();
	Mirror.HostCounts = Counts;
}

void UAtlasSubsystem::OnMirrorChunk(int32 Serial, const TArray<uint8>& Data, int32 Count)
{
	using namespace AtlasMirrorDetail;

	if (Serial != Mirror.Serial || !Mirror.bAssembling || !Mirror.Fresh)
	{
		return;
	}
	TArray<FVector4f> Records;
	TArray<uint8> Flags;
	if (!Unpack(Data, Count, false, Records, Flags))
	{
		UE_LOG(LogFactoryAtlas, Warning, TEXT("Map sync: a chunk of the host's map didn't unpack"));
		return;
	}
	for (FVector4f& Record : Records)
	{
		if (RemapMirrored(Record))
		{
			Mirror.Fresh->Cells[CellOf(Record)].Add(Record);
		}
	}
}

void UAtlasSubsystem::OnMirrorEnd(int32 Serial)
{
	if (Serial != Mirror.Serial || !Mirror.bAssembling)
	{
		return;
	}
	Mirror.bAssembling = false;
	Mirror.bReady = true;
	TryApplyMirror();
}

void UAtlasSubsystem::OnMirrorOps(const TArray<uint8>& Data, int32 Count, const TArray<FIntPoint>& Counts)
{
	using namespace AtlasMirrorDetail;

	TArray<FVector4f> Records;
	TArray<uint8> Flags;
	if (!Unpack(Data, Count, true, Records, Flags))
	{
		UE_LOG(LogFactoryAtlas, Warning, TEXT("Map sync: changes from the host didn't unpack"));
		return;
	}
	for (const FIntPoint& Pair : Counts)
	{
		if (Pair.X >= 0 && Pair.X < MaxTypes)
		{
			if (Mirror.HostCounts.Num() <= Pair.X)
			{
				Mirror.HostCounts.SetNumZeroed(Pair.X + 1);
			}
			Mirror.HostCounts[Pair.X] = Pair.Y;
		}
	}

	const bool bPending = Mirror.bAssembling || Mirror.bReady;
	if (!bPending && !Mirror.bActive)
	{
		return;
	}
	TArray<FOp>& Into = bPending ? Mirror.Buffered : PendingOps;
	for (int32 i = 0; i < Records.Num(); i++)
	{
		FVector4f Record = Records[i];
		if (RemapMirrored(Record))
		{
			Into.Add({ Record, Flags[i] != 0 });
		}
	}
	if (!bPending)
	{
		ApplyMirrorCounts();
	}
	if (Into.Num() > MaxBuffered)
	{
		Pump(false); // Nothing is drawing the map, so nothing else applies them
	}
}

void UAtlasSubsystem::TryApplyMirror()
{
	if (!Mirror.bReady || bJobActive || !Mirror.Fresh)
	{
		return;
	}
	// Versions past the current grid's, so every painter uploads every cell again.
	for (int32 i = 0; i < GridCells; i++)
	{
		Mirror.Fresh->Versions[i] = Grid->Versions[i] + 1;
	}
	// Changes queued from this client's own buildings were for the grid being replaced.
	PendingOps = MoveTemp(Mirror.Buffered);
	Mirror.Buffered.Reset();
	const bool bFirst = !Mirror.bActive;
	Mirror.bReady = false;
	Mirror.bActive = true;
	LaunchJob(MoveTemp(Mirror.Fresh));
	Mirror.Fresh.Reset();
	ApplyMirrorCounts();
	UE_LOG(LogFactoryAtlas, Display, TEXT("Map sync: drawing the host's map%s"), bFirst ? TEXT("") : TEXT(" (refreshed)"));
}

void UAtlasSubsystem::ApplyMirrorCounts()
{
	for (FType& Type : Types)
	{
		Type.Count = 0;
	}
	for (int32 i = 0; i < Mirror.HostCounts.Num(); i++)
	{
		const int32 Mapped = Mirror.TypeMap.IsValidIndex(i) ? Mirror.TypeMap[i] : INDEX_NONE;
		if (Types.IsValidIndex(Mapped))
		{
			Types[Mapped].Count += Mirror.HostCounts[i];
		}
	}
	bMenuDirty = true;
}
