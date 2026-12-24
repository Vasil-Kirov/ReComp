#include "Polymorph.h"
#include "VString.h"
#include "Semantics.h"
#include "Parser.h"
#include "Memory.h"

struct generic_type_mapping
{
	string Name;
	u32 Type;
};

struct pending_generic_struct
{
	const type *Template;
	u32 TypeIdx;
	slice<struct_generic_argument> Arguments;
	slice<generic_type_mapping> ParameterTypes;
};

dynamic<pending_generic_struct> PendingGenericStructs = {};

u32 ResolveByName(u32 TypeIdx,  dict<u32> DefinedGenerics)
{
	slice<u32> GenericIdxs = GetGenericPart(TypeIdx, TypeIdx);
	array<u32> Resolves{GenericIdxs.Count};
	int At = 0;
	for (auto GenericIdx : GenericIdxs)
	{
		const type *G = GetTypeRaw(GenericIdx);
		string Name = GetGenericName(G);
		if(DefinedGenerics.Contains(Name))
		{
			u32 Resolved = DefinedGenerics[Name];
			Resolves[At++] = Resolved;
		}
		else
		{
			Resolves[At++] = GenericIdx;
		}
	}

	u32 Result = ToNonGeneric(TypeIdx, SliceFromArray(Resolves), 0);
	Resolves.Free();
	return Result;
}

u32 FunctionTypeGetNonGeneric(const type *Old, dict<u32> DefinedGenerics)
{
	type *NewFT = AllocType(TypeKind_Function);
	NewFT->Function.Flags = Old->Function.Flags & ~SymbolFlag_Generic;
	NewFT->Function.ArgCount = Old->Function.ArgCount;
	NewFT->Function.Args = (u32 *)AllocatePermanent(sizeof(u32) * Old->Function.ArgCount);
	NewFT->Function.DefaultValues = Old->Function.DefaultValues;
	for(int ArgI = 0; ArgI < Old->Function.ArgCount; ++ArgI)
	{
		u32 TypeIdx = Old->Function.Args[ArgI];
		const type *T = GetTypeRaw(TypeIdx);
		if (IsGeneric(T))
			TypeIdx = ResolveByName(TypeIdx, DefinedGenerics);
		NewFT->Function.Args[ArgI] = TypeIdx;
	}

	array<u32> Returns(Old->Function.Returns.Count);
	uint At = 0;
	For(Old->Function.Returns)
	{
		if(IsGeneric(*it))
		{
			Returns[At++] = ResolveByName(*it, DefinedGenerics);
		}
		else
		{
			Returns[At++] = *it;
		}
	}
	NewFT->Function.Returns = SliceFromArray(Returns);

	
	return AddType(NewFT);
}

u32 PolymorphGenericStruct(const error_info *err_i, const type *PassedStruct, const type *Gen, dict<u32> &DefinedGenerics, u32 ArgTypeIdx)
{
	array<struct_generic_argument> NewArgs(Gen->Struct.GenericArguments.Count);
	ForArray(Idx, Gen->Struct.GenericArguments)
	{
		auto it = &Gen->Struct.GenericArguments.Data[Idx];
		struct_generic_argument Arg = *it;
		if(IsGeneric(it->DefinedAs))
		{
			slice<u32> GenericIdxs = GetGenericPart(it->DefinedAs, it->DefinedAs);
			array<u32> Resolves{GenericIdxs.Count};
			int At = 0;
			for(auto GenericIdx : GenericIdxs)
			{
				const type *Gen = GetTypeRaw(GenericIdx);
				string Name = GetGenericName(Gen);
				u32 *DefinedPtr = DefinedGenerics.GetUnstablePtr(Name);
				if(DefinedPtr == NULL)
				{
					if(!IsGeneric(GetType(ArgTypeIdx)))
						return ArgTypeIdx;
					// @Note: probably reachable
					if(PassedStruct)
					{
						RaiseError(false, *err_i, "Parameter type is an unresolved polymorphic type");
						return Basic_error;
					}
					else
					{
						RaiseError(false, *err_i, "Return type is an unresolved polymorphic type");
						return Basic_error;
					}
				}
				Resolves[At++] = *DefinedPtr;
			}
			Arg.DefinedAs = ToNonGeneric(it->DefinedAs, SliceFromArray(Resolves), 0);
			Resolves.Free();
		}
		else if(it->DefinedAs == INVALID_TYPE)
		{
			if(PassedStruct == nullptr)
			{
				RaiseError(false, *err_i, "Function signature returns a generic struct without a type parameter!");
				return Basic_error;
			}
			Arg.DefinedAs = PassedStruct->Struct.GenericArguments[Idx].DefinedAs;
		}
		NewArgs[Idx] = Arg;
	}
	u32 AsDefined = ResolveGenericStruct(Gen, SliceFromArray(NewArgs), &DefinedGenerics);
	DefinedGenerics.Add(Gen->Struct.Name, AsDefined);


	type *Defined = LockTypeModify(AsDefined);


	UnlockTypeModify(Defined);
	
	return AsDefined;
}

u32 GenericFunctionPolymorphSignature(checker *Checker, dict<u32> &DefinedGenerics, node *Call, node *FnNode, u32 FnTi)
{
	const type *FnT = GetType(FnTi);
	Assert(FnT->Kind == TypeKind_Function);
	Assert(IsGeneric(FnT));
	for(int ArgI = 0; ArgI < FnT->Function.ArgCount; ++ArgI)
	{
		u32 ArgTypeIdx = FnT->Function.Args[ArgI];
		const type *T = GetTypeRaw(ArgTypeIdx);
		auto Arg = FnNode->Fn.Args[ArgI]->Var;
		if(HasBasicFlag(T, BasicFlag_TypeID))
		{
			u32 T = GetTypeFromTypeNode(Checker, Call->Call.Args[ArgI]);
			if(!DefinedGenerics.Add(*Arg.Name, T))
			{
				// @Note: Unreachable?
				RaiseError(false, *FnNode->Fn.Args[ArgI]->ErrorInfo,
						"Redefined polymorphic type %s", Arg.Name->Data);
				return Basic_error;
			}
		}
		else if(IsGeneric(T))
		{
			if(Arg.IsAutoDefineGeneric)
			{
				u32 ExprTypeIdx = Call->Call.ArgTypes[ArgI];
				if(IsUntyped(ExprTypeIdx))
				{
					ExprTypeIdx = UntypedGetType(ExprTypeIdx);
					FillUntypedStack(Checker, ExprTypeIdx);
				}

				auto GenericIdxs = GetGenericPart(ArgTypeIdx, ArgTypeIdx);
				auto DefinedIdxs = GetGenericPart(ExprTypeIdx, ArgTypeIdx);
				Assert(GenericIdxs.Count == DefinedIdxs.Count);
				ForArray(Idx, GenericIdxs)
				{
					if (!IsGenericAtIdxAutoDefine(Arg.TypeNode, Idx))
						continue;

					auto GenericIdx = GenericIdxs[Idx];
					auto DefineIdx  = DefinedIdxs[Idx];
					const type *GenT = GetTypeRaw(GenericIdx);
					Assert(IsGeneric(GenT));
					if(DefineIdx == Basic_error)
					{
						RaiseError(false, *Call->Call.Args[ArgI]->ErrorInfo, "Couldn't resolve generic parameter from this argument");
						return Basic_error;
					}

					if(GenT->Kind == TypeKind_Struct)
					{
						const type *Defined = GetType(DefineIdx);
						Assert(Defined->Kind == TypeKind_Struct);
						ForArray(Idx, GenT->Struct.GenericArguments)
						{
							auto it = GenT->Struct.GenericArguments[Idx];
							if(!it.IsAutoDefine)
								continue;

							auto Definitions = GetGenericPart(it.DefinedAs, it.DefinedAs);
							for (auto Def : Definitions)
							{
								string Name = GetGenericName(GetTypeRaw(Def));
								if(!DefinedGenerics.Add(Name, Defined->Struct.GenericArguments[Idx].DefinedAs))
								{
									// @Note: Unreachable?
									RaiseError(false, *FnNode->Fn.Args[ArgI]->ErrorInfo,
											"Redefined polymorphic type %s", Name.Data);
									return Basic_error;
								}
							}
						}
					}
					else
					{
						string Name = GetGenericName(GenT);
						if(!DefinedGenerics.Add(Name, DefineIdx))
						{
							// @Note: Unreachable?
							RaiseError(false, *FnNode->Fn.Args[ArgI]->ErrorInfo,
									"Redefined polymorphic type %s", Name.Data);
							return Basic_error;
						}
					}
				}
			}
		}
	}

	for(int ArgI = 0; ArgI < FnT->Function.ArgCount; ++ArgI)
	{
		if(ArgI >= Call->Call.Args.Count)
			break;

		auto err_i = Call->Call.Args[ArgI]->ErrorInfo;
		u32 ArgTypeIdx = FnT->Function.Args[ArgI];
		const type *T = GetTypeRaw(ArgTypeIdx);
		if(IsGeneric(T))
		{
			u32 Passed = Call->Call.ArgTypes[ArgI];
			u32 AsDefined = ResolveGeneric(T, ArgTypeIdx, Passed, DefinedGenerics, err_i);
			if (AsDefined == Basic_error)
				return Basic_error;
			TypeCheckAndPromote(Checker, err_i, AsDefined, Call->Call.ArgTypes[ArgI], NULL,
					&Call->Call.Args.Data[ArgI], "Polymorphic argument resolves to type %s but expression is of incompatible type %s");
		}
	}

	For(FnT->Function.Returns)
	{
		if(IsGeneric(*it))
		{
			auto err_i = Call->ErrorInfo;
			slice<u32> GenericIdxs = GetGenericPart(*it, *it);
			for (auto GenericIdx : GenericIdxs)
			{
				const type *GenT = GetTypeRaw(GenericIdx);
				if(GenT->Kind == TypeKind_Struct)
				{
					PolymorphGenericStruct(err_i, nullptr, GenT, DefinedGenerics, *it);
				}
				else
				{
					string Name = GetGenericName(GenT);
					u32 *DefinedPtr = DefinedGenerics.GetUnstablePtr(Name);
					if(DefinedPtr == NULL)
					{
						// @Note: probably reachable
						RaiseError(false, *err_i, "return of function is an unresolved polymorphic type");
						return Basic_error;
					}
				}
			}
		}
	}
	return FunctionTypeGetNonGeneric(FnT, DefinedGenerics);
}

symbol *GenerateFunctionFromPolymorphicCall(checker *Checker, node *Call)
{
	symbol *FnSym = FindSymbolFromNode(Checker, Call->Call.Fn);
	if(!FnSym)
	{
		RaiseError(false, *Call->ErrorInfo, "Couldn't find polymorphic function symbol");
		return nullptr;
	}

	dict<u32> DefinedGenerics = {};
	u32 NonGeneric = GenericFunctionPolymorphSignature(Checker, DefinedGenerics, Call, FnSym->Node, FnSym->Type);
	if (NonGeneric == Basic_error)
		return nullptr;
	// @THREADING
	For(FnSym->Generated)
	{
		if(it->T == NonGeneric)
			return it->S;
	}

	node *NewFnNode = CopyASTNode(FnSym->Node);
	NewFnNode->Fn.FnModule = FnSym->Checker->Module;
	string_builder Builder = MakeBuilder();
	Builder.printf("While parsing generic call to %s at %s(%d:%d)\n",
			FnSym->Name->Data, Call->ErrorInfo->FileName, Call->ErrorInfo->Range.StartLine, Call->ErrorInfo->Range.StartChar);
	
	string LastBonusMessage = GetBonusMessage();
	SetBonusMessage(MakeString(Builder));

	stack<scope*> SaveScopes = Checker->Scope;
	if(FnSym->Checker == Checker)
	{
		Checker->Scope = {};
	}

	size_t Before = GenericReplacements.Count;
	for(auto [Key, T] : DefinedGenerics)
	{
		AddGenericReplacement(Key, T);
	}

	auto b = MakeBuilder();
	b.printf("%s<%s>", FnSym->Name->Data, GetTypeName(NonGeneric));
	string GenericName = MakeString(b);

	NewFnNode->Fn.Flags = NewFnNode->Fn.Flags & ~SymbolFlag_Generic;
	NewFnNode->Fn.Name = DupeType(GenericName, string);
	NewFnNode->Fn.TypeIdx = NonGeneric;

	// @THREADING
	symbol *NewSym = CreateFunctionSymbol(FnSym->Checker, NewFnNode);
	FnSym->Generated.Push(generic_generated{.T = NonGeneric, .S = NewSym});
	bool Success = FnSym->Checker->Module->Globals.Add(GenericName, NewSym);
	if(!Success)
	{
		symbol *s = FnSym->Checker->Module->Globals[GenericName];
		RaiseError(false, *Call->ErrorInfo, "--- COMPILER BUG ---\nCouldn't add generic function %s.\nTypes %s | %s", GenericName.Data, GetTypeName(NonGeneric), GetTypeName(s->Type));
		return nullptr;
	}
	Assert(Success);
	// @THREADING

	AnalyzeFunctionBody(FnSym->Checker, NewFnNode->Fn.Body, NewFnNode, NonGeneric, FnSym->Node);

	symbol *s = FnSym->Checker->Module->Globals[GenericName];
	s->Node->Fn.AlreadyAnalyzed = true;
	//NewFnNode->Fn.AlreadyAnalyzed = true;

	ClearGenericReplacement(Before);

	if(FnSym->Checker == Checker)
	{
		Checker->Scope = SaveScopes;
	}

	SetBonusMessage(LastBonusMessage);
	FnSym->Checker->Nodes->Push(NewFnNode);
	return NewSym;
}

void FillGenericStructInstance(u32 TypeIdx, const type *StructT, slice<struct_generic_argument> GenArgs, dict<u32> *ParameterTypes)
{
	bool IsStillGeneric = false;
	For(GenArgs)
	{
		if(IsGeneric(it->DefinedAs))
			IsStillGeneric = true;
	}

	type *New = AllocType(TypeKind_Struct);
	*New = *StructT;
	New->Struct.Flags &= ~StructFlag_Opaque;
	if(!IsStillGeneric)
		New->Struct.Flags &= ~StructFlag_Generic;
	New->Struct.Name = GetTypeRaw(TypeIdx)->Struct.Name;
	New->Struct.GenericArguments = GenArgs;

	array<struct_member> Members(StructT->Struct.Members.Count);
	ForArray(Idx, StructT->Struct.Members)
	{
		auto m = StructT->Struct.Members[Idx];
		if(IsGeneric(m.Type))
		{
			auto GenericIdxs = GetGenericPart(m.Type, m.Type);
			array<u32> Resolves{GenericIdxs.Count};
			int At = 0;
			for (auto GenericIdx : GenericIdxs)
			{
				const type *G = GetTypeRaw(GenericIdx);
				if(G->Kind == TypeKind_Struct)
				{
					u32 Resolved = ResolveGenericStruct(G, GenArgs, ParameterTypes);
					Resolves[At++] = Resolved;
				}
				else
				{
					Assert(G->Kind == TypeKind_Generic);

					u32 Resolved = INVALID_TYPE;
					if(ParameterTypes && ParameterTypes->Contains(G->Generic.Name))
					{
						Resolved = ParameterTypes->operator[](G->Generic.Name);
					}
					if(Resolved == INVALID_TYPE)
					{
						For(GenArgs)
						{
							if(it->Name == G->Generic.Name)
							{
								Resolved = it->DefinedAs;
								break;
							}
						}
					}
					Assert(Resolved != INVALID_TYPE);
					Resolves[At++] = Resolved;
				}
			}
			m.Type = ToNonGeneric(m.Type, SliceFromArray(Resolves), 0);
			Resolves.Free();
		}
		Members[Idx] = m;
	}
	New->Struct.Members = SliceFromArray(Members);

	FillOpaqueStruct(TypeIdx, *New);
}

void ResolvePendingGenericStructs()
{
	for(size_t Idx = 0; Idx < PendingGenericStructs.Count; ++Idx)
	{
		auto Pending = PendingGenericStructs[Idx];
		if(Pending.Template->Kind != TypeKind_Struct)
		{
			ErrorOutType(Pending.TypeIdx);
			continue;
		}
		Assert((Pending.Template->Struct.Flags & StructFlag_Opaque) == 0);

		dict<u32> ParameterTypes{};
		for(auto Mapping : Pending.ParameterTypes)
			ParameterTypes.Add(Mapping.Name, Mapping.Type);

		FillGenericStructInstance(Pending.TypeIdx, Pending.Template, Pending.Arguments,
				Pending.ParameterTypes.Count ? &ParameterTypes : nullptr);
	}
	PendingGenericStructs.Clear();
}

u32 ResolveGenericStruct(const type *StructT, slice<struct_generic_argument> GenArgs, dict<u32> *ParameterTypes)
{
	Assert(StructT->Kind == TypeKind_Struct);

	// @Note: not sure about doing this, could a generic struct ever have a name like Foo<T><B>?
	// Vasko - 06/24/2026
	string_builder B = {};
	for(int i = 0; i < StructT->Struct.Name.Size && StructT->Struct.Name.Data[i] != '<'; ++i)
	{
		B += StructT->Struct.Name.Data[i];
	}
	string Name = GetGenericResolvedStructName(MakeString(B), GenArgs);
	u32 Found = FindStructCanFail(Name);
	if(Found != Basic_error)
		return Found;

	bool IsStillGeneric = false;
	For(GenArgs)
	{
		if(IsGeneric(it->DefinedAs))
			IsStillGeneric = true;
	}

	type *New = AllocType(TypeKind_Struct);
	*New  = *StructT;
	if(!IsStillGeneric)
		New->Struct.Flags &= ~StructFlag_Generic;
	New->Struct.Name = Name;
	New->Struct.GenericArguments = GenArgs;
	u32 ResT = AddTypeWithName(New, Name, false);

	if(StructT->Struct.Flags & StructFlag_Opaque)
	{
		dynamic<generic_type_mapping> Mappings = {};
		if(ParameterTypes)
		{
			for(auto [Name, Type] : *ParameterTypes)
				Mappings.Push(generic_type_mapping{Name, Type});
		}
		PendingGenericStructs.Push(pending_generic_struct{
			.Template = StructT,
			.TypeIdx = ResT,
			.Arguments = GenArgs,
			.ParameterTypes = SliceFromArray(Mappings),
		});
		return ResT;
	}

	FillGenericStructInstance(ResT, StructT, GenArgs, ParameterTypes);
	return ResT;
}

