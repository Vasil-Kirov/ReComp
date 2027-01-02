#include "Semantics.h"
#include "CommandLine.h"
#include "ConstVal.h"
#include "DumpInfo.h"
#include "Dynamic.h"
#include "Errors.h"
#include "Globals.h"
#include "Lexer.h"
#include "Log.h"
#include "Module.h"
#include "Parser.h"
#include "Platform.h"
#include "Type.h"
#include "Memory.h"
#include "VString.h"
#include "Polymorph.h"
#include "GlobalGuard.h"
#include <optional>
#include <tuple>
extern uint TypeCount;

void FillUntypedStack(checker *Checker, u32 Type)
{
	if(Type == Basic_error)
		return;

	const type *TypePtr = GetType(Type);
	if(IsGeneric(TypePtr))
		return;

	if(TypePtr->Kind == TypeKind_Pointer)
		Type = Basic_int;
	if(IsUntyped(Type))
	{
		for(int i = Checker->UntypedStack.Data.Count-1; i >= 0; --i)
		{
			u32 *ToGiveType = Checker->UntypedStack.Data[i];
			*ToGiveType = Type;
		}
	}
	else
	{
		while(!Checker->UntypedStack.IsEmpty())
		{
			u32 *ToGiveType = Checker->UntypedStack.Pop();
			*ToGiveType = Type;
		}
	}
}

slice<std::pair<symbol*, int>> FindSimilarGlobalsInModule(module *Module, string Name)
{
	const int MINIMAL_DISTANCE = 5;

	array<std::pair<symbol*, int>> MostSimilar(3);
	For(MostSimilar)
	{
		*it = std::pair(nullptr, INT32_MAX);
	}

	// Find the 3 shortest distance symbols
	for(auto [_, it] : Module->Globals)
	{
		i32 Distance = DistanceBetweenStrings(Name, *it->Name, MINIMAL_DISTANCE);
		if(Distance == INT32_MAX || Distance >= MAX(1, ((ssize_t)it->Name->Size)-2))
			continue;

		int MaxIdx = -1;
		int Longest = 0;
		ForArray(Idx, MostSimilar)
		{
			if(MostSimilar[Idx].second > Distance && MostSimilar[Idx].second > Longest)
			{
				MaxIdx = Idx;
				Longest = MostSimilar[Idx].second;
			}
		}
		if(MaxIdx != -1)
			MostSimilar[MaxIdx] = std::pair(it, Distance);
	}

	// sort it
	ForArray(i, MostSimilar)
	{
		for(size_t j = i+1; j < MostSimilar.Count; ++j)
		{
			if(MostSimilar[i].second > MostSimilar[j].second)
			{
				SWAP(MostSimilar[i], MostSimilar[j]);
			}
		}
	}

	For(MostSimilar)
	{
		if(it->second == INT32_MAX)
			continue;
		LDEBUG("%s - distance = %d", it->first->Name->Data, it->second);
	}

	return SliceFromArray(MostSimilar);
}

void RaiseErrorForMissingSymbol(module *M, string SymbolName, const error_info *ErrorInfo, bool Abort)
{
	auto Found = FindSimilarGlobalsInModule(M, SymbolName);
	bool HasSimilars = false;
	For(Found)
		if(it->second != INT32_MAX)
			HasSimilars = true;

	if(!HasSimilars)
	{
		RaiseError(Abort, *ErrorInfo,
				"Cannot find public symbol %s in module %s",
				SymbolName.Data, M->Name.Data);
	}
	else
	{
		auto b = MakeBuilder();
		b.printf("Cannot find public symbol %s in module %s\n",
				SymbolName.Data, M->Name.Data);
		b.printf("Similarly named symbols in module %s:\n\n", M->Name.Data);
		ForArray(Idx, Found)
		{
			auto it = &Found.Data[Idx];
			if(it->second == INT32_MAX)
				break;
			if(Idx != 0)
				b += '\n';

			auto s = it->first;
			Assert(s->Node);
			auto ei = s->Node->ErrorInfo;
			string Region = GetInfoRegionWhole(*ei);
			string LinePrefix = {};

			{
				auto tmp_b = MakeBuilder();
				tmp_b.printf("%s(%d:%d) ", ei->FileName, ei->Range.StartLine, ei->Range.StartChar);
				LinePrefix = MakeString(tmp_b);
			}

			b.printf("%*s" 
					 "%s| %.*s"
					 "%*s",
					 (int)LinePrefix.Size+2, "|\n",
					 LinePrefix.Data, (int)Region.Size, Region.Data,
					 (int)LinePrefix.Size+2, "|\n");
		}
		string Error = MakeString(b);
		RaiseError(Abort, *ErrorInfo,
				"%.*s",
				(int)Error.Size, Error.Data);
	}
}

u32 FindEnumTypeNoModuleRenaming(const string *NamePtr)
{
	string Name = *NamePtr;
	for(int I = 0; I < TypeCount; ++I)
	{
		const type *Type = GetType(I);
		if(Type->Kind == TypeKind_Enum)
		{
			if(Name == Type->Enum.Name)
			{
				return I;
			}
		}
	}
	return Basic_error;
}

u32 FindStructTypeNoModuleRenaming(const string *NamePtr)
{
	string Name = *NamePtr;
	for(int I = 0; I < TypeCount; ++I)
	{
		const type *Type = GetType(I);
		if(Type->Kind == TypeKind_Struct)
		{
			if(Name == Type->Struct.Name)
			{
				return I;
			}
		}
	}
	return Basic_error;
}

std::optional<u32> TryGetArraySize(checker *Checker, node *Node)
{
	if(!Node)
		return std::nullopt;
	switch(Node->Type)
	{
		case AST_CONSTANT:
		{
			if(Node->Constant.Value.Type != const_type::Integer)
				break;
			if(Node->Constant.Value.Int.IsSigned)
			{
				if(Node->Constant.Value.Int.Signed < 0)
					break;
				if(Node->Constant.Value.Int.Signed >= UINT32_MAX)
					break;
				return Node->Constant.Value.Int.Signed;
			}
			if(Node->Constant.Value.Int.Unsigned > UINT32_MAX)
				break;

			return Node->Constant.Value.Int.Unsigned;
		} break;
		case AST_ID:
		{
			auto s = FindSymbol(Checker, Node->ID.Name);
			if(s)
			{
				if((s->Flags & SymbolFlag_Const) == 0)
					break;
				if(!s->Node || s->Node->Type != AST_DECL)
					break;
				return TryGetArraySize(Checker, s->Node->Decl.Expression);
			}
			s = Checker->Module->Globals[*Node->ID.Name];
			if(s)
			{
				if((s->Flags & SymbolFlag_Const) == 0)
					break;
				if(!s->Node || s->Node->Type != AST_DECL)
					break;
				return TryGetArraySize(Checker, s->Node->Decl.Expression);
			}
		} break;
		case AST_BINARY:
		{
			auto lo = TryGetArraySize(Checker, Node->Binary.Left);
			auto ro = TryGetArraySize(Checker, Node->Binary.Right);
			if(!lo.has_value() || !ro.has_value())
				break;
			auto l = lo.value();
			auto r = ro.value();
			switch(Node->Binary.Op)
			{
				case '+':
				return l + r;
				case '-':
				return l - r;
				case '*':
				return l * r;
				case '/':
				if(r == 0)
					break;
				return l / r;
				default: break;
			}
		} break;
		default:
		break;
	}
	return std::nullopt;
}

u32 FindType(checker *Checker, const string *Name, const string *ModuleNameOptional)
{
	string N = *Name;
	string ModuleName;
	if(ModuleNameOptional == NULL)
	{
		ModuleName = Checker->Module->Name;
	}
	else
	{
		ModuleName = *ModuleNameOptional;
	}

	string AsModule = StructToModuleName(N, ModuleName);
	u32 FoundOnMap = LookupNameOnTypeMap(&AsModule);
	if(FoundOnMap != Basic_error)
		return FoundOnMap;

	FoundOnMap = LookupNameOnTypeMap(Name);
	if(FoundOnMap != Basic_error)
		return FoundOnMap;

	for(int I = 0; I < TypeCount; ++I)
	{
		const type *Type = GetTypeRaw(I);
		switch(Type->Kind)
		{
			case TypeKind_Basic:
			{
				if(N == Type->Basic.Name)
				{
					return I;
				}
			} break;
			case TypeKind_Struct:
			{
				if(AsModule.Data == NULL)
				{
					string ModuleName;
					if(ModuleNameOptional == NULL)
					{
						ModuleName = Checker->Module->Name;
					}
					else
					{
						ModuleName = *ModuleNameOptional;
					}
					AsModule = StructToModuleName(N, ModuleName);
				}

				if(AsModule == Type->Struct.Name)
				{
					return I;
				}
			} break;
			case TypeKind_Enum:
			{
				if(AsModule.Data == NULL)
				{
					string ModuleName;
					if(ModuleNameOptional == NULL)
					{
						ModuleName = Checker->Module->Name;
					}
					else
					{
						ModuleName = *ModuleNameOptional;
					}
					AsModule = StructToModuleName(N, ModuleName);
				}

				if(AsModule == Type->Enum.Name)
				{
					return I;
				}
			} break;
			case TypeKind_Generic:
			{
				if(IsScopeInOrEq(Type->Generic.Scope, Checker->Scope.TryPeek()))
				{
					if(N == Type->Generic.Name)
					{
						for(int i = GenericReplacements.Count-1; i >= 0; --i)
						{
							if(GenericReplacements[i].Generic == N)
							{
								return GenericReplacements[i].TypeID;
							}
						}
						return I;
					}
				}
			} break;
			default:
			{
			} break;
		}
	}
	return Basic_error;
}

void PopScope(checker *Checker, const error_info *End)
{
	scope *Scope = Checker->Scope.Pop();
	if(DumpingInfo && End && Scope->Symbols.Data_.Count > 0)
	{
		dynamic<symbol> Symbols = {};
		for(auto [_, s] : Scope->Symbols)
		{
			Symbols.Push(s);
		}
		scope_dump S = {
			.From = Scope->ScopeNode->ErrorInfo,
			.To = End,
			.Symbols = SliceFromArray(Symbols),
		};
		AddScopeToDump(S, Scope);
	}
}

u32 FillFunctionArgumentType(checker *Checker, node *Arg, b32 Error, b32 *OutAutoDef)
{
	if(Arg->Var.TypeNode == NULL)
	{
		u32 T = Basic_error;
		if(Arg->Var.Default == NULL)
		{
			RaiseError(false, *Arg->ErrorInfo, "Expected a valid default expression!");
		}
		else
		{
			T = AnalyzeExpression(Checker, Arg->Var.Default);
		}
		if(IsGeneric(T))
		{
			RaiseError(false, *Arg->Var.Default->ErrorInfo, "Unable to evaluate type of expression in function default argument!");
			T = Basic_error;
		}

		if(IsUntyped(T))
		{
			T = UntypedGetType(T);
			FillUntypedStack(Checker, T);
		}
		return T;

	}
	else
	{
		u32 Flags = GetType_NoFlag;
		if (Error)
			Flags |= GetType_Error;
		return GetTypeFromTypeNode(Checker, Arg->Var.TypeNode, Flags, OutAutoDef);
	}
}

symbol *FindSymbolFromNode(checker *Checker, node *Node, module **OutModule)
{
	switch(Node->Type)
	{
		case AST_ID:
		{
			symbol *s = Checker->Module->Globals[*Node->ID.Name];
			if(s)
				return s;
			string NoNamespace = STR_LIT("*");
			For(Checker->Imported)
			{
				if(it->As == NoNamespace)
				{
					// @THREADING: NOT THREAD SAFE (maybe)
					auto Sym = it->M->Globals[*Node->ID.Name];
					if(Sym)
					{
						return Sym;
					}
				}
			}
			return NULL;
		} break;
		case AST_SELECTOR:
		{
			if(Node->Selector.Operand == NULL)
			{
				RaiseError(false, *Node->ErrorInfo, "Invalid context for automatic enum selector");
				return NULL;
			}

			Node->Selector.Index = -1;
			if(Node->Selector.Operand->Type != AST_ID)
			{
				RaiseError(false, *Node->Selector.Operand->ErrorInfo,
						"Invalid use of module");
				return NULL;
			}
			string ModuleName = *Node->Selector.Operand->ID.Name;
			import Import;
			if(!FindImportedModule(Checker->Imported, ModuleName, &Import))
			{
				RaiseError(false, *Node->ErrorInfo, "Couldn't find module %s\n", ModuleName.Data);
				return NULL;
			}
			if(OutModule)
				*OutModule = Import.M;

			module *m = Import.M;
			symbol *s = Import.M->Globals[*Node->Selector.Member];
			if(s)
			{
				if((s->Flags & SymbolFlag_Public) == 0)
				{
					RaiseError(false, *Node->ErrorInfo,
							"Cannot access private member %s in module %s",
							Node->Selector.Member->Data, ModuleName.Data);
				}
				Node->Selector.Operand->ID.Name = DupeType(m->Name, string);
				return s;
			}
			//FindType(Checker, Node->Selector.Member, &m->Name);
			Node->Selector.Operand->ID.Name = DupeType(m->Name, string);
			return NULL;
		} break;
		default: unreachable;
	}
}

slice<default_value> GetDefaultValues(checker *Checker, slice<node *> Vars, u32 *VarTypes)
{
	int DefaultArgCount = 0;
	bool FoundDefaults = false;
	ForArray(I, Vars)
	{
		auto it = Vars[I];
		if(it->Var.Default != NULL)
		{
			u32 Type = VarTypes[I];
			Assert(Type != Basic_error);

			Checker->AutoEnum.Push(Type);


			AnalyzeNode(Checker, it->Var.Default);


			FillUntypedStack(Checker, Type);
			Checker->AutoEnum.Pop();

			DefaultArgCount += 1;
			FoundDefaults = true;
		}
		else if(FoundDefaults)
		{
			RaiseError(false, *it->ErrorInfo, "All default arguments must be after non default arguments");
		}
	}
	
	if(DefaultArgCount == 0) return {};

	array<default_value> DefaultValues(DefaultArgCount);
	int At = 0;
	ForArray(I, Vars)
	{
		auto it = Vars[I];
		if (it->Var.Default)
			DefaultValues[At++] = {.Idx = (int)I, .Default = it->Var.Default};
	}

	return SliceFromArray(DefaultValues);
}

u32 FindTypeNoNamespaceImport(checker *Checker, const string *Name)
{
	string NoNamespace = STR_LIT("*");
	For(Checker->Imported)
	{
		if(it->As == NoNamespace)
		{
			u32 Got = FindType(Checker, Name, &it->M->Name);
			if(Got != Basic_error)
			{
				return Got;
			}
		}
	}
	return Basic_error;
}

static thread_local bool ErrorOnFoundGeneric = false;
u32 GetTypeFromTypeNode(checker *Checker, node *TypeNode, u32 Flags, b32 *OutAutoDef)
{
	if(TypeNode == NULL)
		return Basic_error;

	bool Error = (Flags & GetType_Error) != 0;

	switch(TypeNode->Type)
	{
		case AST_ERROR:
		{
			return Basic_error;
		} break;

		case AST_ID:
		{
			const string *Name = TypeNode->ID.Name;

			u32 Type = FindType(Checker, Name);
			if(Type == Basic_error)
				Type = FindTypeNoNamespaceImport(Checker, Name);

			if(Type == Basic_error)
			{

				if(!Error)
					return Basic_error;
				// @NOTE: is this a good idea?
				RaiseError(false, *TypeNode->ErrorInfo, "Type \"%s\" is not defined", Name->Data);
				return Basic_error;
			}

			const type *T = GetType(Type);
			if ((Flags & GetType_AllowUnresolvedGenericStruct) == 0) {
				if (T->Kind == TypeKind_Struct && (T->Struct.Flags & StructFlag_Generic) != 0) {
					const char *Plural  = "arguments";
					if (T->Struct.GenericArguments.Count == 1)
						Plural  = "argument";
					if ((Flags & GetType_Error) != 0)
						RaiseError(false, *TypeNode->ErrorInfo, "Struct requires %d %s, but none were provided.",T->Struct.GenericArguments.Count, Plural);
					return Basic_error;
				}
			}
			return Type;
		} break;
		case AST_GENSTRUCTTYPE:
		{
			u32 StructTIdx = GetTypeFromTypeNode(Checker, TypeNode->GenericStructType.ID, Flags | GetType_AllowUnresolvedGenericStruct, OutAutoDef);
			if(StructTIdx == Basic_error)
			{
				if(!Error)
					return Basic_error;

				RaiseError(false, *TypeNode->ErrorInfo, "Generic type is not defined.");
				return Basic_error;
			}
			const type *StructT = GetType(StructTIdx);
			if(StructT->Kind != TypeKind_Struct || (StructT->Struct.Flags & StructFlag_Generic) == 0)
			{
				if(!Error)
					return Basic_error;

				RaiseError(false, *TypeNode->ErrorInfo, "Expected a generic struct type for generic arguments, instead got %s", GetTypeName(StructT));
				return Basic_error;
			}
			if (TypeNode->GenericStructType.Args.Count != StructT->Struct.GenericArguments.Count)
			{
				if(!Error)
					return Basic_error;
				const char *Plural  = "arguments";
				if (StructT->Struct.GenericArguments.Count == 1)
					Plural  = "argument";
				RaiseError(false, *TypeNode->ErrorInfo, "Expeceted %d generic %s, got %d instead", StructT->Struct.GenericArguments.Count, Plural, TypeNode->GenericStructType.Args.Count);
				return Basic_error;
			}
			dynamic<struct_generic_argument> GenArgs = {};
			int ArgCount = 0;
			For(TypeNode->GenericStructType.Args)
			{
				b32 IsAutoDefine = false;
				u32 T = GetTypeFromTypeNode(Checker, *it, Flags, &IsAutoDefine);
				if(OutAutoDef)
					*OutAutoDef = *OutAutoDef || IsAutoDefine;


				if(T == Basic_error)
				{
					if(!Error)
						return Basic_error;

					RaiseError(false, *(*it)->ErrorInfo, "Unknown type in generic argument list");
					return Basic_error;
				}
				GenArgs.Push(struct_generic_argument{StructT->Struct.GenericArguments[ArgCount++].Name, T, (bool)IsAutoDefine});
			}

			slice<struct_generic_argument> ArgsS = SliceFromArray(GenArgs);
			return ResolveGenericStruct(StructT, ArgsS, NULL);
		} break;
		case AST_PTRTYPE:
		{
			if(TypeNode->PointerType.Pointed == NULL)
				return GetPointerTo(INVALID_TYPE, TypeNode->PointerType.Flags);
			u32 Pointed = GetTypeFromTypeNode(Checker, TypeNode->PointerType.Pointed, Flags, OutAutoDef);
			if(TypeNode->PointerType.Pointed != NULL && Pointed == Basic_error)
				return Basic_error;
			return GetPointerTo(Pointed, TypeNode->PointerType.Flags);
		} break;
		case AST_ARRAYTYPE:
		{
			u32 MemberType = GetTypeFromTypeNode(Checker, TypeNode->ArrayType.Type, Flags, OutAutoDef);
			if(MemberType == Basic_error)
				return Basic_error;
			if(TypeNode->ArrayType.Expression)
			{
				node *Expr = TypeNode->ArrayType.Expression;
				u32 ExprT = AnalyzeExpression(Checker, Expr);
				if(ExprT == Basic_error)
					return Basic_error;

				auto sz = TryGetArraySize(Checker, Expr);
				if(!sz.has_value())
				{
					RaiseError(false, *Expr->ErrorInfo, "Expression does not produce a valid constant array size.");
				}
				else if(sz.value() < 0)
				{
					RaiseError(false, *Expr->ErrorInfo, "Expected positive integer for array type size, got %llu", sz.value());
				}
				//else if(sz.value() * GetTypeSize(MemberType) >= MB(1))
				//{
				//	RaiseError(false, *Expr->ErrorInfo, "Value given for array type size is too large, it cannot reliably be allocated on the stack. The size is %llu bytes.", sz.value() * GetTypeSize(MemberType));
				//}

				return GetArrayType(MemberType, sz.value_or(0));
			}
			else
			{
				return GetSliceType(MemberType);
			}
		} break;
		case AST_FN:
		{
			return CreateFunctionType(Checker, TypeNode, Error, OutAutoDef);
		} break;
		case AST_SELECTOR:
		{
			node *Operand = TypeNode->Selector.Operand;
			if(Operand == NULL)
			{
				if(!Error)
					return Basic_error;
				RaiseError(false, *TypeNode->ErrorInfo, "Cannot infer type for `.` selector");
				return Basic_error;
			}
			if(Operand->Type != AST_ID)
			{
				u32 Type = GetTypeFromTypeNode(Checker, Operand, Flags, OutAutoDef);
				if(Type != Basic_error)
				{
					if(GetType(Type)->Kind != TypeKind_Enum)
					{
						if(!Error)
							return Basic_error;
						RaiseError(false, *TypeNode->ErrorInfo, "Cannot use `.` selector on type %s", GetTypeName(Type));
					}

					return Type;
				}
				else if(!Error)
					return Basic_error;
				RaiseError(false, *Operand->ErrorInfo, "Expected module name in selector");
				return Basic_error;
			}
			import Import;
			string SearchName = *Operand->ID.Name;
			if(!FindImportedModule(Checker->Imported, SearchName, &Import))
			{
				u32 Type = FindType(Checker, &SearchName, &Checker->Module->Name);
				if(Type == Basic_error)
					Type = FindTypeNoNamespaceImport(Checker, &SearchName); 

				if(Type != Basic_error)
				{
					if(GetType(Type)->Kind != TypeKind_Enum)
					{
						if(!Error)
							return Basic_error;
						RaiseError(false, *TypeNode->ErrorInfo, "Cannot use `.` selector on type %s", GetTypeName(Type));
					}

					return Type;
				}

				if(!Error)
					return Basic_error;
				RaiseError(false, *Operand->ErrorInfo, "Couldn't find module `%s`", Operand->ID.Name->Data);
				return Basic_error;
			}
			u32 Type = FindType(Checker, TypeNode->Selector.Member, &Import.M->Name);
			if(Type == Basic_error)
			{
				if(!Error)
					return Basic_error;
				RaiseError(false, *TypeNode->ErrorInfo, "Type \"%s\" is not defined in module %s", TypeNode->Selector.Member->Data, TypeNode->Selector.Operand->ID.Name->Data);
				return Basic_error;
			}
			return Type;
		} break;
		case AST_GENERIC:
		{
			// @TODO:
			// This is hack so that CreateFunctionType gets an error and knows
			// that it needs a generic argument. That entire function should probably be rewritten
			// @THREADING: Global abuse
			// Vasko - 06/23/2026
			if(ErrorOnFoundGeneric)
				return Basic_error;

			if(!Checker->Scope.TryPeek() || (Checker->Scope.Peek()->ScopeNode->Type != AST_FN))
			{
				if(!Error)
					return Basic_error;
				RaiseError(false, *TypeNode->ErrorInfo, "Declaring generic type outside of function arguments is not allowed");
			}
			if(OutAutoDef)
				*OutAutoDef = true;
			return MakeGeneric(Checker->Scope.Peek(), *TypeNode->Generic.Name);
		} break;
		case AST_TYPEOF:
		{
			if(!Checker->OutOfRun.IsEmpty())
			{
				auto WasScope = Checker->Scope;
				Checker->Scope = Checker->OutOfRun;
				u32 T = AnalyzeExpression(Checker, TypeNode->TypeOf.Expression);
				TypeNode->TypeOf.Type = T;
				Checker->Scope = WasScope;
				return T;
			}
			else
			{
				u32 T = AnalyzeExpression(Checker, TypeNode->TypeOf.Expression);
				TypeNode->TypeOf.Type = T;
				return T;
			}
		} break;
		case AST_STRUCTDECL:
		{
			// @TODO: Cleanup
			type *New = AllocType(TypeKind_Struct);
			New->Struct.Name = *TypeNode->StructDecl.Name;
			u32 Result = AddType(New);
			if(!AnalyzeStructDeclaration(Checker, TypeNode))
				Result = Basic_error;
			return Result;
		} break;
		case AST_UNARY:
		{
			if(TypeNode->Unary.Op == '*')
			{
				if(TypeNode->Unary.Operand == NULL)
					return GetPointerTo(INVALID_TYPE);
				u32 Pointed = GetTypeFromTypeNode(Checker, TypeNode->Unary.Operand, Flags, OutAutoDef);
				if(Pointed == Basic_error)
				{
#if 0
					// @NOTE: Probably not needed?
					if(Error)
						RaiseError(false, *TypeNode->ErrorInfo, "Expected valid type!");
#endif
					return Basic_error;
				}
				return GetPointerTo(Pointed);
			}
			else if(TypeNode->Unary.Op == '?')
			{
				u32 Pointer = GetTypeFromTypeNode(Checker, TypeNode->Unary.Operand, Flags, OutAutoDef);
				if(Pointer == Basic_error)
				{
#if 0
					if(Error)
						RaiseError(false, *TypeNode->ErrorInfo, "Expected valid type!");
#endif
					return Basic_error;
				}
				const type *Pt = GetType(Pointer);
				if(Pt->Kind != TypeKind_Pointer)
				{
					if(Error)
						RaiseError(false, *TypeNode->ErrorInfo, "Cannot use ? on a non pointer type.");
					return Basic_error;
				}
				return GetOptional(Pt);
			}
			else
			{
				if(Error)
					RaiseError(false, *TypeNode->ErrorInfo, "Expected valid type!");
				return Basic_error;
			}
		} break;
		default:
		{
			if(Error)
				RaiseError(false, *TypeNode->ErrorInfo, "Expected valid type!");
			return Basic_error;
		} break;
	}
}

const symbol *FindSymbol(checker *Checker, const string *ID)
{
	for(int i = Checker->Scope.Data.Count-1; i >= 0; i--)
	{
		symbol *s = Checker->Scope.Data[i]->Symbols.GetUnstablePtr(*ID);
		if(s)
			return s;
	}
	symbol *s = Checker->Module->Globals[*ID];
	if(s)
		return s;


	string NoNamespace = STR_LIT("*");
	For(Checker->Imported)
	{
		if(it->As == NoNamespace)
		{
			// @THREADING: NOT THREAD SAFE (maybe)
			auto Sym = it->M->Globals[*ID];
			if(Sym && (Sym->Flags & SymbolFlag_Public) != 0)
			{
				return Sym;
			}
		}
	}

	return NULL;
}

b32 IsLHSAssignable(checker *Checker, node *LHS)
{
	switch(LHS->Type)
	{
		case AST_ID:
		{
			const symbol *Sym = FindSymbol(Checker, LHS->ID.Name);
			if(Sym == NULL)
			{
				RaiseError(false, *LHS->ErrorInfo, "Undeclared identifier %s", LHS->ID.Name->Data);
				return true;
			}
			return (Sym->Flags & SymbolFlag_Const) == 0;
		} break;
		case AST_CAST:
		{
			return IsLHSAssignable(Checker, LHS->Cast.Expression);
		} break;
		case AST_LIST:
		{
			for(node *Item : LHS->List.Nodes)
			{
				if(!IsLHSAssignable(Checker, Item))
					return false;
			}
			return true;
		} break;
		case AST_INDEX:
		{
			return IsLHSAssignable(Checker, LHS->Index.Operand);
		} break;
		case AST_UNARY:
		{
			if(LHS->Unary.Op != T_PTR && LHS->Unary.Op != T_QMARK && LHS->Unary.Op != T_ADDROF)
				return false;
			return IsLHSAssignable(Checker, LHS->Unary.Operand);
		} break;
		case AST_SELECTOR:
		{
			if(LHS->Selector.Operand == NULL)
			{
				RaiseError(false, *LHS->ErrorInfo, "Cannot infer type for `.` selector");
				return true;
			}

			u32 TypeIdx = AnalyzeExpression(Checker, LHS->Selector.Operand);
			if(TypeIdx == Basic_module)
			{
				if(LHS->Selector.Operand->Type != AST_ID)
				{
					RaiseError(false, *LHS->Selector.Operand->ErrorInfo,
							"Invalid use of module");
					return true;
				}
				string ModuleName = *LHS->Selector.Operand->ID.Name;
				import Import;
				if(!FindImportedModule(Checker->Imported, ModuleName, &Import))
				{
					unreachable;
				}
				symbol *s = Import.M->Globals[*LHS->Selector.Member];
				if(s)
				{
					return (s->Flags & SymbolFlag_Public) &&
						((s->Flags & SymbolFlag_Const) == 0);
				}
				else
				{
					RaiseErrorForMissingSymbol(Import.M, *LHS->Selector.Member, LHS->ErrorInfo, false);
					return true;
				}
				unreachable;
			}
			else
			{
				return IsLHSAssignable(Checker, LHS->Selector.Operand);
			}
		} break;
		default:
		{
			return false;
		};
	}
}

u32 GetVariable(checker *Checker, const string *ID, bool *Found)
{
	// @Note: find the last instance of the variable (for shadowing)
	const symbol *Symbol = FindSymbol(Checker, ID);
	*Found = Symbol ? true : false;
	return Symbol ? Symbol->Type : Basic_error;
}

scope *AllocScope(node *Node, scope *Parent)
{
	scope *S = NewType(scope);
	S->ScopeNode = Node;
	S->Parent = Parent;
	S->Symbols = {};
	return S;
}

b32 IsScopeInOrEq(scope *SearchingFor, scope *S)
{
	if(!SearchingFor || !S)
		return SearchingFor == S;

	while(S)
	{
		if(S->ScopeNode == SearchingFor->ScopeNode)
		{
			return true;
		}
		S = S->Parent;
	}
	return false;
}

b32 ScopesMatch(scope *A, scope *B)
{
	if(!A || !B)
		return A == B;
	return A->ScopeNode == B->ScopeNode;
}

class scope_guard {
public:
    scope_guard(checker *Checker, scope *S)
        : Checker(Checker), Active(true)
    {
        Checker->Scope.Push(S);
    }

    ~scope_guard()
    {
        if (Active)
            Checker->Scope.Pop();
    }

    void Release() { Active = false; }

private:
    checker *Checker;
    bool Active;
};

static GlobalGuard<map_int<dict<node*>>> g_SelfFunctions {};

u32 CreateFunctionType(checker *Checker, node *FnNode, bool Error, b32 *OutAutoDef)
{
	bool IsInFn = false;
	scope *CurrScope = Checker->Scope.TryPeek();
	if (CurrScope && CurrScope->ScopeNode->Type == AST_FN)
		IsInFn = true;
	scope *FnScope = AllocScope(FnNode, Checker->Scope.TryPeek());
	scope_guard Scope{Checker, FnScope};
	if (IsInFn && FnNode->Fn.Body.Count == 0) {
		Checker->Scope.Pop();
		Scope.Release();
	}

	FnNode->Fn.FnModule = Checker->Module;

	u32 Flags = FnNode->Fn.Flags;
	ForArray(Idx, FnNode->Fn.Args)
	{
		if(FnNode->Fn.Args[Idx]->Var.TypeNode == (node *)0x1)
		{
			Flags |= SymbolFlag_VarFunc;
			if(Idx + 1 != FnNode->Fn.Args.Count)
			{
				RaiseError(false, *FnNode->Fn.Args[Idx]->ErrorInfo, "Variadic arguments needs to be last in function type, but it is #%d", Idx);
				return Basic_error;
			}
		}
	}

	type *NewType = NewType(type);
	NewType->Kind = TypeKind_Function;
	function_type Function;
	Function.ArgCount = FnNode->Fn.Args.Count - ((Flags & SymbolFlag_VarFunc) ? 1 : 0);
	Function.Args = NULL;
	Function.Flags = Flags;
	Function.Conv = CallConv_Default;

	if(FnNode->Fn.CallConv)
	{
		const string s = *FnNode->Fn.CallConv;
		if(s == "rvc")
			Function.Conv = CallConv_RVC;
		else if(s == "cdecl")
			Function.Conv = CallConv_CDecl;
		else if(s == "stdcall")
		{
			if(g_TargetArch == Arch_x86)
				Function.Conv = CallConv_StdCall;
			else
				Function.Conv = CallConv_CDecl;
		}
		else if(s == "fastcall")
		{
			if(g_TargetArch == Arch_x86)
				Function.Conv = CallConv_FastCall;
			else
				Function.Conv = CallConv_CDecl;
		}
		else if(s == "thiscall")
		{
			if(g_TargetArch == Arch_x86)
				Function.Conv = CallConv_ThisCall;
			else
				Function.Conv = CallConv_CDecl;
		}
		else if(s == "vectorcall")
		{
			if(g_TargetArch == Arch_x86 || g_TargetArch  == Arch_x86_64)
				Function.Conv = CallConv_VectorCall;
			else
				Function.Conv = CallConv_CDecl;
		}
		else if(s == "sysv")
			Function.Conv = CallConv_SystemV;
		else if(s == "msabi")
			Function.Conv = CallConv_Microsoft;
		else
			RaiseError(false, *FnNode->ErrorInfo, "Unknown calling convention: %.*s", s.Size, s.Data);
	}

	if(Function.ArgCount > 0)
		Function.Args = (u32 *)AllocatePermanent(sizeof(u32) * Function.ArgCount);

	bool ErrOnGenSave = ErrorOnFoundGeneric;
	ErrorOnFoundGeneric = true;
	bool NeedToAddGeneric = false;
	for(int I = 0; I < Function.ArgCount; ++I)
	{
		u32 T = GetTypeFromTypeNode(Checker, FnNode->Fn.Args[I]->Var.TypeNode, 0, OutAutoDef);
		if(T == Basic_error)
		{
			NeedToAddGeneric = true;
			break;
		}
	}
	if(!NeedToAddGeneric)
	{
		For(FnNode->Fn.ReturnTypes)
		{
			u32 T = GetTypeFromTypeNode(Checker, *it, 0, OutAutoDef);
			if(T == Basic_error)
			{
				NeedToAddGeneric = true;
				break;
			}
		}
	}
	ErrorOnFoundGeneric = ErrOnGenSave; // @Note: Probably can just set it to false? eh  Vasko - 23/06/2026

	for(int I = 0; I < Function.ArgCount; ++I)
	{
		b32 IsAutoDefine = false;
		node *Arg = FnNode->Fn.Args[I];
		Function.Args[I] = FillFunctionArgumentType(Checker, Arg, Error, &IsAutoDefine);
		if(Function.Args[I] == Basic_error)
			return Basic_error;

		if(IsAutoDefine) {
			if (OutAutoDef)
				*OutAutoDef = true;
		}

		FnNode->Fn.Args[I]->Var.IsAutoDefineGeneric = IsAutoDefine;
		const type *T = GetType(Function.Args[I]);
		if(T->Kind == TypeKind_Function)
			Function.Args[I] = GetPointerTo(Function.Args[I]);
		else if(HasBasicFlag(T, BasicFlag_TypeID))
		{
			if(NeedToAddGeneric)
			{
				MakeGeneric(FnScope, *FnNode->Fn.Args[I]->Var.Name);
			}
		}
		else if(IsGeneric(T))
		{
			FnNode->Fn.Flags |= SymbolFlag_Generic;
			Function.Flags |= SymbolFlag_Generic;
		}
	}

	if(FnNode->Fn.ReturnTypes.IsValid())
	{
		array<u32> Returns = array<u32>(FnNode->Fn.ReturnTypes.Count);
		ForArray(Idx, FnNode->Fn.ReturnTypes)
		{
			u32 Flags = 0;
			if (Error)
				Flags |= GetType_Error;
			Returns[Idx] = GetTypeFromTypeNode(Checker, FnNode->Fn.ReturnTypes[Idx], Flags, OutAutoDef);
			if (IsGeneric(Returns[Idx]))
			{
				FnNode->Fn.Flags |= SymbolFlag_Generic;
				Function.Flags |= SymbolFlag_Generic;
			}
			if(Returns[Idx] == Basic_error)
				return Basic_error;
		}

		Function.Returns = SliceFromArray(Returns);

		// @Note: Prevents a bug where the tuple type is generated
		// at the code generation stage while changing function types for the native
		// architecture, which leads to the type not being entered into the type map
		// - Vasko 22/09/2026
		if(FnNode->Fn.ReturnTypes.Count)
		{
			ReturnsToType(Function.Returns);
		}
	}
	else
	{
		Function.Returns = {};
	}

	if(Function.Returns.IsValid())
	{
		ForArray(Idx, Function.Returns)
		{
			if(IsGeneric(Function.Returns[Idx]))
			{
				FnNode->Fn.Flags |= SymbolFlag_Generic;
				Function.Flags |= SymbolFlag_Generic;
			}
		}
	}

	if(Function.Flags & SymbolFlag_Self)
	{
		if(Function.ArgCount < 1 || GetType(Function.Args[0])->Kind != TypeKind_Pointer)
		{
			RaiseError(false, *FnNode->ErrorInfo, "Function marked with #self needs to have an argument of type pointer as its first argument.");
			return Basic_error;
		}
	}

	Function.DefaultValues = GetDefaultValues(Checker, FnNode->Fn.Args, Function.Args);
	
	NewType->Function = Function;
	FnNode->Fn.Flags |= Function.Flags;
	u32 Result = AddType(NewType);
	if(Function.Flags & SymbolFlag_Self)
	{
		const type *T = GetType(Result);
		u32 Added = g_SelfFunctions.with_lock([FnNode, T, Result] (map_int<dict<node*>> v) -> u32 {
				Assert(T->Kind == TypeKind_Function);
				Assert(T->Function.ArgCount > 0);

				if (v.Contains(T->Function.Args[0]))
				{
					auto Dict = v[T->Function.Args[0]];
					if(Dict.Contains(*FnNode->Fn.Name))
					{
						RaiseError(false, *FnNode->ErrorInfo, "Type %s already has a #self function with the name %.*s, this is a redefinition",
								GetTypeName(T->Function.Args[0]), (int)FnNode->Fn.Name->Size, FnNode->Fn.Name->Data);
						return Basic_error;
					}
					else
					{
						Dict.Add(*FnNode->Fn.Name, FnNode);
					}
				}
				else
				{
					dict<node*> NewDict{};
					NewDict.Add(*FnNode->Fn.Name, FnNode);
					v.Add(T->Function.Args[0], NewDict);
				}
				return Result;
		});
		if (Added == Basic_error)
			return Basic_error;
	}
	return Result;
}

void FunctionAddArugmentsToScope(checker *Checker, const type *FnT, slice<node *> Args)
{
	for(int I = 0; I < FnT->Function.ArgCount; ++I)
	{
		node *Arg = Args[I];
		u32 flags = 0;
		const type *ArgT = GetType(FnT->Function.Args[I]);
		if(IsFnOrPtr(ArgT))
			flags |= SymbolFlag_Function;
		if(!IsLoadableType(ArgT))
			flags |= SymbolFlag_Const;
		if(*Arg->Var.Name != "_")
			AddVariable(Checker, Arg->ErrorInfo, FnT->Function.Args[I], Arg->Var.Name, Arg, flags);
	}
}

struct track_var_info
{
	bool Used;
	bool IsArg;
	const error_info *ErrorInfo;
};

struct unused_var_track
{
	stack<dict<track_var_info>> VarStack;
};

void CheckVarDictForUnusedWarnings(dict<track_var_info> &Vars)
{
	for (auto [Name, Info] : Vars)
	{
		if (!Info.Used)
		{
			const char *Desc = "Variable";
			if (Info.IsArg)
			{
				Desc = "Function argument";
			}
			RaiseError(true, *Info.ErrorInfo, "%s %.*s is not used.", Desc, (int)Name.Size, Name.Data);
		}
	}
	Vars.Free();
}

bool UnusedVarWalker(node *Node, void *Arg)
{
	unused_var_track *Track = (unused_var_track *)Arg;
	switch (Node->Type)
	{
		case AST_DECL:
		{
			WalkASTNode(Node->Decl.Expression, UnusedVarWalker, Arg);

			if (Node->Decl.LHS->Type == AST_ID)
			{
				node *LHS = Node->Decl.LHS;
				if (*LHS->ID.Name != "_")
					Track->VarStack.Peek().Add(*LHS->ID.Name, {false, false, LHS->ErrorInfo});
			}
			if (Node->Decl.LHS->Type == AST_LIST)
			{
				for (node *it : Node->Decl.LHS->List.Nodes)
				{
					if (it->Type == AST_ERROR)
						return false;
					Assert(it->Type == AST_ID);
					if (*it->ID.Name != "_")
						Track->VarStack.Peek().Add(*it->ID.Name, {false, false, it->ErrorInfo});
				}
			}
			return false; // Don't walk through LHS because it will be detected as usage
		} break;
		case AST_ID:
		{
			for (ssize_t i = Track->VarStack.Data.Count-1; i >= 0; --i)
			{
				auto Var = Track->VarStack.Data[i].GetUnstablePtr(*Node->ID.Name);
				if (Var)
				{
					Var->Used = true;
					break;
				}
			}
		} break;
		case AST_SCOPE:
		{
			if (Node->ScopeDelimiter.IsUp)
			{
				Track->VarStack.Push({});
			}
			else
			{
				auto Scope = Track->VarStack.Pop();
				CheckVarDictForUnusedWarnings(Scope);
			}
		} break;
		default:
		{
		} break;
	}
	return true;
}

void RaiseWarningsForUnusedVariables(slice<node *> FnArgs, slice<node *> Body)
{
	if (g_DisableWarnings)
		return;

	auto Tracker = NewType(unused_var_track);
	*Tracker = {};
	Tracker->VarStack.Push({});
	for(node *Node : FnArgs)
	{
		if (Node == NULL || Node == (node *)0x1)
			continue;
		if (!StringStartsWith(*Node->Var.Name, STR_LIT("_")) && Node->Var.Type != Basic_type) {
			Tracker->VarStack.Peek().Add(*Node->ID.Name, {false, true, Node->ErrorInfo});
		}
	}
	for(node *Node : Body)
	{
		WalkASTNode(Node, UnusedVarWalker, Tracker);
	}
	auto Last = Tracker->VarStack.Pop();
	CheckVarDictForUnusedWarnings(Last);
	Tracker->VarStack.Data.Free();
}

void AnalyzeFunctionBody(checker *Checker, dynamic<node *> &Body, node *FnNode, u32 FunctionTypeIdx, node *ScopeNode)
{
	if(FnNode->Fn.AlreadyAnalyzed)
		return;

	if(FnNode->Fn.Name && *FnNode->Fn.Name == STR_LIT("__compiler_break")) {
		TRAP
	}

	auto WasScope = Checker->Scope;
	Checker->Scope = {};

	slice<u32> Save = Checker->CurrentFnReturnTypeIdx;
	if(!ScopeNode)
		Checker->Scope.Push(AllocScope(FnNode, Checker->Scope.TryPeek()));
	else
		Checker->Scope.Push(AllocScope(ScopeNode, Checker->Scope.TryPeek()));

	const type *FunctionType = GetType(FunctionTypeIdx);
	Checker->CurrentFnReturnTypeIdx = FunctionType->Function.Returns;

	FunctionAddArugmentsToScope(Checker, FunctionType, FnNode->Fn.Args);
	if(FunctionType->Function.Flags & SymbolFlag_VarFunc && !IsForeign(FunctionType))
	{
		int I = FunctionType->Function.ArgCount;
		node *Arg = FnNode->Fn.Args[I];
		u32 flags = SymbolFlag_Const;
		u32 ArgType = FindStruct(STR_LIT("base.Arg"));
		u32 Type = GetSliceType(ArgType);
		if(*Arg->Var.Name != "_")
			AddVariable(Checker, Arg->ErrorInfo, Type, Arg->Var.Name, Arg, flags);

	}

	b32 FoundReturn = false;
	ForArray(Idx, Body)
	{
		node *Node = Body[Idx];
		if(Node->Type == AST_RETURN)
			FoundReturn = true;
		AnalyzeNode(Checker, Node);
	}

	slice<node *>BodySlice = SliceFromArray(Body);
	CheckBodyForUnreachableCode(BodySlice);

	if(!FoundReturn && Body.Count != 0)
	{
		if(FunctionType->Function.Returns.Count != 0)
		{
			u32 T = ReturnsToType(FunctionType->Function.Returns);
			RaiseError(false, *Body[Body.Count-1]->ErrorInfo, "Missing a return statement in function that returns %s", GetTypeName(T));
		}
		Body.Push(MakeReturn(Body[Body.Count-1]->ErrorInfo, NULL));
	}

	if (Body.Count != 0)
		RaiseWarningsForUnusedVariables(FnNode->Fn.Args, SliceFromArray(Body));

	const error_info *End = NULL;
	if(Body.Count > 0)
		End = Body[Body.Count-1]->ErrorInfo;
	PopScope(Checker, End);
	Checker->CurrentFnReturnTypeIdx = Save;
	Checker->Scope = WasScope;

}

int FindVectorAccessor(string Name, const type *T, const error_info *ErrorInfo)
{
	string Names[] = {
		STR_LIT("x"),
		STR_LIT("y"),
		STR_LIT("z"),
		STR_LIT("w"),
	};

	int Found = -1;
	auto len = ARR_LEN(Names);
	for(int i = 0; i < len; ++i)
	{
		if (Names[i] == Name)
		{
			Found = i;
			break;
		}
	}

	if(Found == -1 || Found >= T->Vector.ElementCount)
	{
		RaiseError(false, *ErrorInfo, "%s is not a member of %s", Name.Data, GetTypeName(T));
		Found = -1;
	}
	return Found;
}

b32 IsConstant(checker *Checker, node *Expr)
{
	if(Expr->Type == AST_ID)
	{
		auto s = Checker->Module->Globals[*Expr->ID.Name];
		if(s) return (s->Flags & SymbolFlag_Const) != 0;

		string NoNamespace = STR_LIT("*");
		For(Checker->Imported)
		{
			if(it->As == NoNamespace)
			{
				auto s = it->M->Globals[*Expr->ID.Name];
				if(s) return (s->Flags & SymbolFlag_Const) != 0;
			}
		}
		return false;

	}

	if(Expr->Type == AST_RESERVED)
		return true;
	if(Expr->Type == AST_CONSTANT || Expr->Type == AST_CHARLIT)
		return true;
	if(Expr->Type == AST_EMBED)
		return true;
	if(Expr->Type == AST_RUN)
		return true;
	if(Expr->Type == AST_SIZE || Expr->Type == AST_TYPEOF)
		return true;

	// @TODO: currently interpreter has no way of tracking
	// lambda pointers to write in the binary, once this is fixed
	// this can be declared as a constant expression
	// Vasko - 10/04/2026
	//if(Expr->Type == AST_LAMBDA)
	//	return true;

	if(Expr->Type == AST_SELECTOR)
	{
		if(Expr->Selector.Operand == NULL)
			return true;

		u32 T = AnalyzeExpression(Checker, Expr->Selector.Operand);
		if(T == Basic_type)
			return true;
		return IsConstant(Checker, Expr->Selector.Operand);
	}


	if(Expr->Type == AST_BINARY)
	{
		return IsConstant(Checker, Expr->Binary.Left) && IsConstant(Checker, Expr->Binary.Right);
	}

	if(Expr->Type == AST_CAST)
		return IsConstant(Checker, Expr->Cast.Expression);
	if(Expr->Type == AST_UNARY)
		return IsConstant(Checker, Expr->Unary.Operand);
	if(Expr->Type == AST_INDEX)
		return IsConstant(Checker, Expr->Index.Operand) && IsConstant(Checker, Expr->Index.Expression);
	if(Expr->Type == AST_TYPELIST)
	{
		For(Expr->TypeList.Items)
		{
			Assert((*it)->Type == AST_LISTITEM);
			if(!IsConstant(Checker, (*it)->Item.Expression))
				return false;
		}
		return true;
	}

	return false;
}

void AnalyzeReturn(checker *Checker, u32 RetType, node **ExprIn, const error_info *erri)
{
	node *Expr = *ExprIn;
	Checker->AutoEnum.Push(RetType);
	u32 Result = AnalyzeExpression(Checker, Expr);
	Checker->AutoEnum.Pop();

	const type *Type = GetType(Result);
	const type *Return = GetType(RetType);
	const type *Promotion = NULL;

	if(Checker->CurrentFnReturnTypeIdx.Count > 1)
	{
		if(Type->Kind != TypeKind_Struct || (Type->Struct.Flags & StructFlag_FnReturn) == 0)
		{
			RaiseError(false, *erri, "Function expects %d values to be returned but only 1 was provided", Checker->CurrentFnReturnTypeIdx.Count);
		}
		else if(Type->Struct.Members.Count != Checker->CurrentFnReturnTypeIdx.Count)
		{
			RaiseError(false, *erri, "Function expects %d values to be returned but %d were provided", Checker->CurrentFnReturnTypeIdx.Count, Type->Struct.Members.Count);
		}
		for (int Idx = 0; Idx < Checker->CurrentFnReturnTypeIdx.Count; ++Idx)
		{
			const type *Expected = GetType(Return->Struct.Members[Idx].Type);
			const type *Given = GetType(Type->Struct.Members[Idx].Type);
			if(!IsTypeCompatible(Expected, Given, nullptr, true))
			{
				RaiseError(false, *erri, "Return expression #%d does not match function return type!\n"
						"Expected: %s\n"
						"Got: %s",
						Idx+1,
						GetTypeName(Expected),
						GetTypeName(Given));
				return;
			}
		}
		return;
	}

	if(!IsTypeCompatible(Return, Type, &Promotion, true))
	{
RetErr:
		RaiseError(false, *erri, "Type of return expression does not match function return type!\n"
				"Expected: %s\n"
				"Got: %s",
				GetTypeName(Return),
				GetTypeName(Type));
		return;
	}
	if(Promotion)
	{
		promotion_description Promote = PromoteType(Promotion, Return, Type, RetType, Result);
		if(Promote.To == Result)
			goto RetErr;
		if(!IsUntyped(Type))
			*ExprIn = MakeCast(erri, Expr, NULL, Promote.From, Promote.To);
		else
		{
			FillUntypedStack(Checker, Promote.To);
		}
	}
}

std::optional<slice<node *>> CheckAndGetLambdaArgs(node *Expr, int ExpectedArgCount)
{
	dynamic<node*> Args = {};
	if(Expr->Lambda.Args->Type == AST_ID)
	{
		Args.Push(Expr->Lambda.Args);
	}
	else if(Expr->Lambda.Args->Type == AST_LIST)
	{
		for(node *Node : Expr->Lambda.Args->List.Nodes)
		{
			if(Node->Type != AST_ID)
			{
				RaiseError(false, *Node->ErrorInfo, "Unexpected expression in lambda list of arguments, expected only names for arguments.");
				return std::nullopt;
			}
			Args.Push(Node);
		}
	}
	else
	{
		RaiseError(false, *Expr->Lambda.Args->ErrorInfo, "Expected arguments for lambda here, either a name or list of names.");
		return std::nullopt;
	}
	if(Args.Count != ExpectedArgCount)
	{
		RaiseError(false, *Expr->ErrorInfo, "Deduced type for lambda requires %d %s, but %d %s provided.",
				ExpectedArgCount, ExpectedArgCount == 1 ? "argument" : "arguments",
				Args.Count, Args.Count == 1 ? "was" : "were");
		return std::nullopt;
	}
	return SliceFromArray(Args);
}

node *TryResolveSelfFunction(u32 OperandT, string Selected)
{
	auto pt = GetPointerTo(OperandT);
	return g_SelfFunctions.with_lock([pt, Selected](map_int<dict<node*>> map) -> node*{
			auto dp = map.GetUnstablePtr(pt);
			if(!dp)
				return nullptr;
			auto n = dp->GetUnstablePtr(Selected);
			if(!n)
				return nullptr;
			return *n;
	});
}

u32 AnalyzeAtom(checker *Checker, node *Expr)
{
	u32 Result = Basic_error;
	switch(Expr->Type)
	{
		case AST_ID:
		{
			bool Found = false;
			//const symbol *Symbol = FindSymbol(Checker, Expr->ID.Name);
			Result = GetVariable(Checker, Expr->ID.Name, &Found);
			if(!Found)
			{
				symbol *Sym = Checker->Module->Globals[*Expr->ID.Name];
				if(Sym)
				{
					Result = Sym->Type;
					break;
				}

				string NoNamespace = STR_LIT("*");
				if(Result == Basic_error)
				{
					For(Checker->Imported)
					{
						if(it->As == NoNamespace)
						{
							// @THREADING: NOT THREAD SAFE (maybe)
							auto Sym = it->M->Globals[*Expr->ID.Name];
							if(Sym)
							{
								if((Sym->Flags & SymbolFlag_Public) == 0)
								{
									RaiseError(false, *Expr->ErrorInfo,
											"Cannot access private member %s in module %s.",
											Expr->ID.Name->Data, it->M->Name.Data);
								}
								Result = Sym->Type;
								break;
							}
						}
					}
				}
				if(Result == Basic_error)
				{
					import Import;
					string Name = *Expr->ID.Name;
					if(FindImportedModule(Checker->Imported, Name, &Import))
					{
						Result = Basic_module;
					}
				}
				if(Result == Basic_error)
				{
					u32 Find = FindType(Checker, Expr->ID.Name);
					if(Find != Basic_error)
					{
						Result = Basic_type;
						Expr->ID.Type = Find;
					}
					else
					{
						For(Checker->Imported)
						{
							if(it->As == NoNamespace)
							{
								u32 Got = FindType(Checker, Expr->ID.Name, &it->M->Name);
								if(Got != Basic_error)
								{
									Result = Basic_type;
									Expr->ID.Type = Got;
									break;
								}
							}
						}
					}
				}
				if(Result == Basic_error)
				{
					RaiseError(false, *Expr->ErrorInfo, "Refrenced variable %s is not declared.", Expr->ID.Name->Data);
					return Basic_error;
				}
			}
			const type *Type = GetType(Result);
			if(Type->Kind == TypeKind_Function)
				Result = GetPointerTo(Result);
		} break;
		case AST_ERROR:
		{
			Result = Basic_error;
		} break;
		case AST_OR:
		{
			u32 Ti = AnalyzeExpression(Checker, Expr->Or.Operand);
			Expr->Or.OperandT = Ti;
			if (Ti == Basic_error)
			{
				Result = Basic_error;
				break;
			}
			u32 ExpectYieldT = Basic_error;
			const type *T = GetType(Ti);
			if (IsTypeMultiReturn(T))
			{
				Assert(T->Kind == TypeKind_Struct);
				Assert(T->Struct.Members.Count > 1);
				ExpectYieldT = T->Struct.Members[0].Type;
				const type *SndT = GetType(T->Struct.Members[1].Type);
				if (HasBasicFlag(SndT, BasicFlag_Boolean))
				{
					Expr->Or.OrType = or_type::BoolOk;
				}
				else if(SndT->Kind == TypeKind_Enum)
				{
					Expr->Or.OrType = or_type::EnumZero;
				}
				else
				{
					RaiseError(false, *Expr->ErrorInfo, "Invalid type for `or` expression: %s.", GetTypeName(T));
					Result = Basic_error;
					break;
				}
			}
			else
			{
				if (T->Kind != TypeKind_Pointer || (T->Pointer.Flags & PointerFlag_Optional) == 0)
				{
					if (T->Kind == TypeKind_Pointer)
					{
						RaiseError(false, *Expr->ErrorInfo, "Pointer type for `or` expression is not nullable: %s.", GetTypeName(T));
					}
					else
					{
						RaiseError(false, *Expr->ErrorInfo, "Invalid type for `or` expression: %s.", GetTypeName(T));
					}
					Result = Basic_error;
					break;
				}
				Expr->Or.OrType = or_type::PtrNotNull;
				ExpectYieldT = GetNonOptional(T);
			}

			Expr->Or.ResultT = Basic_error;
			Expr->Or.LastYieldNode = NULL;
			if (Expr->Or.Expr)
			{
				Expr->Or.ResultT = AnalyzeExpression(Checker, Expr->Or.Expr);
				Expr->Or.ResultT = TypeCheckAndPromote(Checker, Expr->ErrorInfo, ExpectYieldT, Expr->Or.ResultT, nullptr, &Expr->Or.Expr, "or expected a value of type %s, but got type %s.");
			}
			else
			{
				b32 FoundReturn = false;

				Checker->Scope.Push(AllocScope(Expr, Checker->Scope.TryPeek()));
				AnalyzeInnerBody(Checker, Expr->Or.Body);
				Checker->Scope.Pop();

				for(node *Node : Expr->Or.Body)
				{
					if(Node->Type == AST_RETURN || Node->Type == AST_YIELD || Node->Type == AST_BREAK || Node->Type == AST_CONTINUE) {
						FoundReturn = true;
						break;
					}
					if(Node->Type == AST_CALL) {
						const type *T = GetType(Node->Call.Type);
						if (T->Kind == TypeKind_Pointer)
							T = GetType(T->Pointer.Pointed);
						if (T->Kind == TypeKind_Function) {
							if ((T->Function.Flags & SymbolFlag_NoReturn) != 0) {
								FoundReturn = true;
								break;
							}
						}
					}
				}
				if (!FoundReturn) {
					RaiseError(false, *Expr->ErrorInfo, "`or` block needs to exit with one of the following: yield, return, continue, break.");
				}
				if (Expr->Or.LastYieldNode && Expr->Or.ResultT != Basic_error) {
					Expr->Or.ResultT = TypeCheckAndPromote(Checker, Expr->ErrorInfo, ExpectYieldT, Expr->Or.ResultT, nullptr, Expr->Or.LastYieldNode, "or expected a yield of type %s, but got type %s.");
				}
			}
			if (IsUntyped(Expr->Or.ResultT))
			{
				Checker->UntypedStack.Push(&Expr->Or.ResultT);
			}
			Result = ExpectYieldT;
		} break;
		case AST_SLICE:
		{
			u32 Ti = AnalyzeExpression(Checker, Expr->Slice.Operand);
			const type *T = GetType(Ti);
			switch(T->Kind)
			{
				case TypeKind_Pointer:
				{
					if(T->Pointer.Pointed == INVALID_TYPE)
					{
						RaiseError(false, *Expr->ErrorInfo, "Cannot slice opaque pointer.");
						Result = Basic_error;
						goto AnalyzeAtomEnd;
					}
					const type *Pointed = GetType(T->Pointer.Pointed);
					if(Pointed->Kind == TypeKind_Function)
					{
						RaiseError(false, *Expr->ErrorInfo, "Cannot slice function pointer.");
						Result = Basic_error;
						goto AnalyzeAtomEnd;
					}
					if(Expr->Slice.To == NULL)
					{
						RaiseError(false, *Expr->ErrorInfo, "End of slice must be provided when slicing a pointer.");
					}
					Result = GetSliceType(T->Pointer.Pointed);
				} break;
				case TypeKind_Array:
				{
					Result = GetSliceType(T->Array.Type);
				} break;
				case TypeKind_Slice:
				{
					Result = Ti;
				} break;
				case TypeKind_Basic:
				{
					if(IsString(T))
					{
						Result = Basic_string;
					}
					else
					{
						RaiseError(false, *Expr->ErrorInfo, "Cannot slice type %s.", GetTypeName(T));
						Result = Basic_error;
						goto AnalyzeAtomEnd;
					}
				} break;
				default:
				{
					RaiseError(false, *Expr->ErrorInfo, "Cannot slice type %s.", GetTypeName(T));
					Result = Basic_error;
					goto AnalyzeAtomEnd;
				} break;
			}
			u32 FromT = INVALID_TYPE;
			u32 ToT = INVALID_TYPE;
			if(Expr->Slice.From)
			{
				FromT = AnalyzeExpression(Checker, Expr->Slice.From);
				if(!HasBasicFlag(GetType(FromT), BasicFlag_Integer))
				{
					RaiseError(false, *Expr->Slice.From->ErrorInfo, "Slice expression needs to be of an integral type, this one is of type %s.", GetTypeName(FromT));
				}
			}
			if(Expr->Slice.To)
			{
				ToT = AnalyzeExpression(Checker, Expr->Slice.To);
				if(!HasBasicFlag(GetType(ToT), BasicFlag_Integer))
				{
					RaiseError(false, *Expr->Slice.From->ErrorInfo, "Slice expression needs to be of an integral type, this one is of type %s.", GetTypeName(ToT));
				}
			}
			if(!IsUntyped(FromT) && FromT != INVALID_TYPE && IsUntyped(ToT))
			{
				FillUntypedStack(Checker, FromT);
				Expr->Slice.ExprFromT = FromT;
				Expr->Slice.ExprToT = FromT;
			}
			else if(IsUntyped(FromT) && !IsUntyped(ToT) && ToT != INVALID_TYPE)
			{
				FillUntypedStack(Checker, ToT);
				Expr->Slice.ExprFromT = ToT;
				Expr->Slice.ExprToT = ToT;
			}
			else if(IsUntyped(FromT) || IsUntyped(ToT))
			{
				FillUntypedStack(Checker, Basic_int);
				Expr->Slice.ExprFromT = Basic_int;
				Expr->Slice.ExprToT = Basic_int;
			}
			else
			{
				Expr->Slice.ExprFromT = FromT;
				Expr->Slice.ExprToT = ToT;
			}

			Expr->Slice.OperandType = Ti;
		} break;
		case AST_POSTOP:
		{
			const char *op = "incremented";
			if(Expr->PostOp.Type == T_MMIN)
				op = "decremented";
			if(!IsLHSAssignable(Checker, Expr->Unary.Operand))
			{
				RaiseError(false, *Expr->ErrorInfo, "Expression cannot be %s.", op);
			}
			u32 T = AnalyzeExpression(Checker, Expr->PostOp.Operand);
			if(!HasBasicFlag(GetType(T), BasicFlag_Integer) && GetType(T)->Kind != TypeKind_Pointer)
			{
				RaiseError(false, *Expr->ErrorInfo, "Operator can only be used on integers and pointers, but expression is of type %s.", GetTypeName(T));
			}
			Expr->PostOp.TypeIdx = T;
			Result = T;
		} break;
		case AST_FILE_LOCATION:
		{
			Result = FindStruct(STR_LIT("base.FileLocation"));
		} break;
		case AST_IFX:
		{
			AnalyzeBooleanExpression(Checker, &Expr->IfX.Expr);
			u32 IfTrue = AnalyzeExpression(Checker, Expr->IfX.True);
			u32 IfFalse = AnalyzeExpression(Checker, Expr->IfX.False);
			Result = TypeCheckAndPromote(Checker, Expr->IfX.True->ErrorInfo, IfTrue, IfFalse, &Expr->IfX.True, &Expr->IfX.False, "if expression left and right side are incompatible. Left: %s Right: %s.");
			Expr->IfX.TypeIdx = Result;
			if(IsUntyped(Result))
				Checker->UntypedStack.Push(&Expr->IfX.TypeIdx);
		} break;
		case AST_LAMBDA:
		{
			u32 FnTi = Basic_error;
			const type *FnT = nullptr;
			for(ssize_t i = ((ssize_t)Checker->AutoEnum.Data.Count)-1; i >= 0; --i)
			{
				const type *T = GetType(Checker->AutoEnum.Data[i]);
				if(T->Kind == TypeKind_Function)
				{
					FnT = T;
					FnTi = Checker->AutoEnum.Data[i];
					break;
				}
				if(T->Kind == TypeKind_Pointer && T->Pointer.Pointed != INVALID_TYPE)
				{
					const type *Pointed = GetType(T->Pointer.Pointed);
					if(Pointed->Kind == TypeKind_Function)
					{
						FnT = Pointed;
						FnTi = T->Pointer.Pointed;
						break;
					}
				}
			}
			if(FnT == nullptr)
			{
				RaiseError(false, *Expr->ErrorInfo, "Invalid context for a lambda, couldn't deduce a function type.");
				goto AnalyzeAtomEnd;
			}
			Assert(FnTi != Basic_error);
			auto ArgsRes = CheckAndGetLambdaArgs(Expr, FnT->Function.ArgCount);
			if(ArgsRes == std::nullopt)
				goto AnalyzeAtomEnd;
			slice<node*> Args = ArgsRes.value();
			array<node*> ArgVars = {Args.Count};
			int At = 0;
			for(node *Arg : Args)
			{
				if (Arg->Type == AST_ERROR)
					goto AnalyzeAtomEnd;

				Assert(Arg->Type == AST_ID);
				if(FnT->Function.Args[At] == Basic_error)
					goto AnalyzeAtomEnd;
				node *TypeNode = TypeNodeFromType(Arg->ErrorInfo, GetType(FnT->Function.Args[At]));
				if(!TypeNode)
				{
					RaiseError(false, *Arg->ErrorInfo, "Type %s cannot be passed to lambda.", GetTypeName(FnT->Function.Args[At]));
					goto AnalyzeAtomEnd;
				}
				ArgVars[At] = MakeVar(Arg->ErrorInfo, Arg->ID.Name, TypeNode, nullptr);
				At++;
			}
			array<node*> Rets = {FnT->Function.Returns.Count};
			for(int i = 0; i < FnT->Function.Returns.Count; ++i)
			{
				if(FnT->Function.Returns[i] == Basic_error)
					goto AnalyzeAtomEnd;
				Rets[i] = TypeNodeFromType(Expr->ErrorInfo, GetType(FnT->Function.Returns[i]));
				if(!Rets[i])
				{
					RaiseError(false, *Expr->ErrorInfo, "Function return type %s cannot be used by lambda.", GetTypeName(FnT->Function.Returns[i]));
					goto AnalyzeAtomEnd;
				}
			}

			// @Note: duplicates code from Parser's TypeNodeFromType, could just pass FnT but error messages would be worse
			// Vasko - 06/26/2026
			node *Fn = MakeFunction(Expr->ErrorInfo, nullptr, nullptr, nullptr, nullptr, nullptr, SliceFromArray(ArgVars), SliceFromArray(Rets), FnT->Function.Flags);
			string LambdaName = MakeLambdaName(Expr->ErrorInfo);
			Fn->Fn.Name = DupeType(LambdaName, string);
			symbol *Sym = AnalyzeFunctionDecl(Checker, Fn);
			if(!Sym)
			{
				Result = Basic_error;
				goto AnalyzeAtomEnd;
			}
			if(IsGeneric(Sym->Type))
			{
				RaiseError(false, *Expr->ErrorInfo, "Lambdas cannot be generic");
				goto AnalyzeAtomEnd;
			}
			if(FnT->Function.Flags & SymbolFlag_VarFunc)
			{
				RaiseError(false, *Expr->ErrorInfo, "Lambdas cannot have var args");
				goto AnalyzeAtomEnd;
			}
			if(Expr->Lambda.SingleExpr)
			{
				if(FnT->Function.Returns.Count > 0)
				{
					Expr->Lambda.SingleExpr = MakeReturn(Expr->Lambda.SingleExpr->ErrorInfo, Expr->Lambda.SingleExpr);
				}
				dynamic<node *> Body = {};
				Body.Push(MakeScope(Expr->ErrorInfo, true));
				Body.Push(Expr->Lambda.SingleExpr);
				Body.Push(MakeScope(Expr->ErrorInfo, false));
				AnalyzeFunctionBody(Checker, Body, Fn, Sym->Type);
				Expr->Lambda.Body = SliceFromArray(Body);
			}
			else
			{
				dynamic<node *> Body = {};
				for(node *n : Expr->Lambda.Body)
					Body.Push(n);
				AnalyzeFunctionBody(Checker, Body, Fn, Sym->Type);
				Expr->Lambda.Body = SliceFromArray(Body);
			}
			Expr->Lambda.FnT = Sym->Type;
			Expr->Lambda.ArgsVar = SliceFromArray(ArgVars);
			Expr->Lambda.Fn = Fn;
			Result = GetPointerTo(Sym->Type);
		} break;
		case AST_RUN:
		{
			if(Expr->Run.Body.Count == 0)
			{
				RaiseError(false, *Expr->ErrorInfo, "#run expected an expression");
				break;
			}
			else if(Expr->Run.Body.Count != 1)
			{
				RaiseError(false, *Expr->ErrorInfo, "#run in expression expected a single expression as argument");
			}
			string WasBonus = BonusErrorMessage;
			SetBonusMessage(STR_LIT("While evaluating compile time #run. Keep in mind that local variables and function arguments are not available."));

			auto CurrentScope = Checker->Scope;
			auto WasOutOfRun = Checker->OutOfRun;

			Checker->Scope = {};
			Checker->Scope.Push(AllocScope(Expr));

			if(Checker->OutOfRun.IsEmpty())
				Checker->OutOfRun = CurrentScope;

			Result = AnalyzeExpression(Checker, Expr->Run.Body[0]);

			Checker->Scope = CurrentScope;
			Checker->OutOfRun = WasOutOfRun;

			Expr->Run.TypeIdx = Result;
			Expr->Run.IsExprRun = true;

			SetBonusMessage(WasBonus);
#if 0
			if(Result != INVALID_TYPE)
			{
				const type *T = GetType(Result);
				if(T->Kind != TypeKind_Basic && T->Kind != TypeKind_Pointer)
				{
					RaiseError(false, *Expr->ErrorInfo, "#run cannot give a value of type %s", GetTypeName(T));
				}
			}
#endif
		} break;
		case AST_LIST:
		{
			if(Expr->List.Nodes.Count < 2)
			{
				RaiseError(false, *Expr->ErrorInfo, "Expected expressions between , operator");
				return Basic_error;
			}
			u32 AutoType = Basic_error;
			for(ssize_t i = ((ssize_t)Checker->AutoEnum.Data.Count)-1; i >= 0; --i)
			{
				const type *T = GetType(Checker->AutoEnum.Data[i]);
				if(T->Kind == TypeKind_Struct && T->Struct.Flags & StructFlag_FnReturn && T->Struct.Members.Count == Expr->List.Nodes.Count)
				{
					AutoType = Checker->AutoEnum.Data[i];
					break;
				}
			}

			const type *Auto = NULL;
			if (AutoType != Basic_error)
				Auto = GetType(AutoType);

			auto SaveAutoEnum = Checker->AutoEnum;
			Checker->AutoEnum = {};

			array<u32> Ts(Expr->List.Nodes.Count);
			uint At = 0;
			For(Expr->List.Nodes)
			{
				if (Auto)
					Checker->AutoEnum.Push(Auto->Struct.Members[At].Type);

				Ts[At] = AnalyzeExpression(Checker, *it);

				if (Auto)
					Checker->AutoEnum.Pop();

				const type *T = GetType(Ts[At]);
				if(IsUntyped(T))
				{
					if (Auto) {
						Ts[At] = Auto->Struct.Members[At].Type;
					} else {
						Ts[At] = UntypedGetType(T);
					}
					FillUntypedStack(Checker, Ts[At]);
					//RaiseError(false, *Expr->ErrorInfo, "Untyped expressions are not allowed in `,` lists. "
							//"You can cast the untyped values.");
				}
				At++;
			}

			Checker->AutoEnum.Data.Free();
			Checker->AutoEnum = SaveAutoEnum;

			Expr->List.Types = SliceFromArray(Ts);
			Expr->List.WholeType = ReturnsToType(SliceFromArray(Ts));
			Result = Expr->List.WholeType;
		} break;
		case AST_TYPEINFO:
		{
			u32 ExprTypeIdx = AnalyzeExpression(Checker, Expr->TypeInfoLookup.Expression);
			const type *ExprType = GetType(ExprTypeIdx);
			if(!HasBasicFlag(ExprType, BasicFlag_TypeID))
			{
				RaiseError(false, *Expr->ErrorInfo, "type_info expected an expression with a type of `type`, got: %s",
						GetTypeName(ExprType));
			}
			u32 TypeInfoType = FindStruct(STR_LIT("base.TypeInfo"));
			Expr->TypeInfoLookup.Type = TypeInfoType;
			Result = GetPointerTo(TypeInfoType);
		} break;
		case AST_SWITCH:
		{
			u32 ExprTypeIdx = AnalyzeExpression(Checker, Expr->Switch.Expression);
			const type *ExprType = GetType(ExprTypeIdx);
			if(IsUntyped(ExprType))
			{
				ExprTypeIdx = UntypedGetType(ExprType);
				FillUntypedStack(Checker, ExprTypeIdx);
				ExprType = GetType(ExprTypeIdx);
			}

			if(!IsTypeMatchable(ExprType))
			{
				RaiseError(false, *Expr->ErrorInfo, "Type %s cannot be used for a switch expression", GetTypeName(ExprType));
				break;
			}
			if(Expr->Switch.Cases.Count == 0)
			{
				RaiseError(false, *Expr->ErrorInfo, "`switch` expression has no cases");
			}

			Checker->AutoEnum.Push(ExprTypeIdx);

			b32 FoundDefault = false;
			ForArray(Idx, Expr->Switch.Cases)
			{
				node *Case = Expr->Switch.Cases[Idx];
				if(Case->Case.Value->Type == AST_ID && *Case->Case.Value->ID.Name == STR_LIT("_"))
				{
					if(FoundDefault)
					{
						RaiseError(false, *Case->ErrorInfo, "Multiple default cases in switch");
					}
					FoundDefault = true;
					// default:
					Case->Case.Value = NULL;
				}
				else
				{
					if(Case->Case.Value->Type == AST_LIST)
					{
						slice<node *> Values = Case->Case.Value->List.Nodes;
						For(Values)
						{
							if(!IsConstant(Checker, *it))
							{
								RaiseError(false, *Case->Case.Value->ErrorInfo, "Case value must be constant");
							}

							u32 CaseTypeIdx = AnalyzeExpression(Checker, *it);
							TypeCheckAndPromote(Checker, (*it)->ErrorInfo, ExprTypeIdx, CaseTypeIdx, NULL, it, "Cannot switch expression of type %s with case of type %s");
						}
					}
					else
					{
						if(!IsConstant(Checker, Case->Case.Value))
						{
							RaiseError(false, *Case->Case.Value->ErrorInfo, "Case value must be constant");
						}

						u32 CaseTypeIdx = AnalyzeExpression(Checker, Case->Case.Value);
						TypeCheckAndPromote(Checker, Case->ErrorInfo, ExprTypeIdx, CaseTypeIdx, NULL, &Case->Case.Value, "Cannot switch expression of type %s with case of type %s");
					}
				}
			}

			Checker->AutoEnum.Pop();

			Result = INVALID_TYPE;

			Checker->Scope.Push(AllocScope(Expr, Checker->Scope.TryPeek()));
			ForArray(Idx, Expr->Switch.Cases)
			{
				Expr->Switch.ReturnType = INVALID_TYPE;
				node *Case = Expr->Switch.Cases[Idx];
				if(!Case->Case.Body.IsValid())
				{
					RaiseError(false, *Case->ErrorInfo, "Missing body for case in switch statement");
					continue;
				}

				Checker->Scope.Push(AllocScope(Case, Checker->Scope.TryPeek()));
				for(int BodyIdx = 0; BodyIdx < Case->Case.Body.Count; ++BodyIdx)
				{
					AnalyzeNode(Checker, Case->Case.Body[BodyIdx]);
				}
				if(Idx == 0)
				{
					Result = Expr->Switch.ReturnType;
				}
				else
				{
					if(Result == INVALID_TYPE && Expr->Switch.ReturnType != INVALID_TYPE)
					{
						RaiseError(false, *Case->ErrorInfo, "Trying to yield a value in case when previous case doesn't");
					}
					else if(Expr->Switch.ReturnType == INVALID_TYPE && Result != INVALID_TYPE)
					{
						RaiseError(false, *Case->ErrorInfo, "Not yielding a value in case when previous case yields value of type %s", GetTypeName(Result));
					}
					else if(Expr->Switch.ReturnType != INVALID_TYPE && Result != INVALID_TYPE)
					{
						Result = TypeCheckAndPromote(Checker, Case->ErrorInfo, Result, Expr->Switch.ReturnType, NULL, Expr->Switch.LastYieldNode, "switch expected a yield of type %s based on previous cases, but got type %s");
					}
				}
				CheckBodyForUnreachableCode(Case->Case.Body);
				const error_info *End = NULL;
				if(Case->Case.Body.Count > 0)
					End = Case->Case.Body[Case->Case.Body.Count-1]->ErrorInfo;
				PopScope(Checker, End);
			}
			Checker->Scope.Pop();

			Expr->Switch.SwitchType = ExprTypeIdx;
			Expr->Switch.ReturnType = Result;

			if(IsUntyped(Expr->Switch.ReturnType))
			{
				Checker->UntypedStack.Push(&Expr->Switch.ReturnType);
			}
		} break;
		case AST_RESERVED:
		{
			using rs = reserved;
			switch(Expr->Reserved.ID)
			{
				case rs::Null:
				{
					Result = NULLType;
				} break;
				case rs::False:
				case rs::True:
				{
					Result = Basic_bool;
				} break;
				case rs::Inf:
				case rs::NaN:
				{
					Result = Basic_UntypedFloat;
					Checker->UntypedStack.Push(&Expr->Reserved.Type);
				} break;
				default: unreachable;
			}
			Expr->Reserved.Type = Result;
		} break;
		case AST_CALL:
		{
			u32 CallTypeIdx = AnalyzeExpression(Checker, Expr->Call.Fn);
			if(CallTypeIdx == Basic_error)
				return Basic_error;

			const type *CallType = GetType(CallTypeIdx);
			if(!IsCallable(CallType))
			{
				RaiseError(false, *Expr->ErrorInfo, "Trying to call a non function type \"%s\"", GetTypeName(CallType));
				return Basic_error;
			}
			if(CallType->Kind == TypeKind_Pointer)
			{
				CallTypeIdx = CallType->Pointer.Pointed;
				CallType = GetType(CallType->Pointer.Pointed);
			}
			Assert(CallType->Kind == TypeKind_Function);

			if(CallType->Function.Flags & SymbolFlag_Intrinsic)
			{
				if(Expr->Call.Fn->Type != AST_ID && Expr->Call.Fn->Type != AST_SELECTOR)
				{
					RaiseError(false, *Expr->Call.Fn->ErrorInfo, "Invalid call to intrinsic. Intrinsics must be called directly.");
					return Basic_error;
				}
				else
				{
					symbol *s = FindSymbolFromNode(Checker, Expr->Call.Fn);
					if(!CheckIntrinsic(*s->Name))
					{
						RaiseError(false, *Expr->Call.Fn->ErrorInfo, "Unknown intrinsic %s. Are you taking a function pointer to an intrinsic? That is not allowed.", Expr->Call.Fn->ID.Name->Data);
					}
					Expr->Call.SymName = *s->Name;
				}
			}
			if(CallType->Function.Flags & SymbolFlag_Self && Expr->Call.Fn->Type == AST_SELECTOR)
			{
				array<node *> Args{Expr->Call.Args.Count+1};
				size_t At = 0;
				Args[At++] = MakeUnary(Expr->Call.Fn->ErrorInfo, Expr->Call.Fn->Selector.Operand, T_ADDROF);
				for(node *Arg : Expr->Call.Args)
				{
					Args[At++] = Arg;
				}
				Expr->Call.Args = SliceFromArray(Args);
			}

			if(Expr->Call.Args.Count != CallType->Function.ArgCount)
			{
				bool NoIncorrectArgs = false;
				if(CallType->Function.Flags & SymbolFlag_VarFunc && Expr->Call.Args.Count > CallType->Function.ArgCount)
					NoIncorrectArgs = true;

				if(Expr->Call.Args.Count < CallType->Function.ArgCount)
				{
					if(CallType->Function.DefaultValues.Count + Expr->Call.Args.Count >= CallType->Function.ArgCount)
						NoIncorrectArgs = true;
				}

				if(!NoIncorrectArgs)
				{
					RaiseError(false, *Expr->ErrorInfo, "Incorrect number of arguments, needed %d got %d",
							CallType->Function.ArgCount, Expr->Call.Args.Count);
					Result = GetReturnType(CallType);
					break;
				}
			}

			{
				dynamic<u32> ArgTypes = {};
				ForArray(Idx, Expr->Call.Args)
				{
					if(CallType->Function.ArgCount > Idx)
					{
						Checker->AutoEnum.Push(CallType->Function.Args[Idx]);
					}
					u32 ExprTypeIdx = Basic_error;
					if(CallType->Function.ArgCount > Idx && CallType->Function.Flags & SymbolFlag_Generic && Expr->Call.Args[Idx]->Type == AST_LAMBDA)
					{
						ExprTypeIdx = CallType->Function.Args[Idx];
					}
					else
					{
						ExprTypeIdx = AnalyzeExpression(Checker, Expr->Call.Args[Idx]);
					}
					const type *ExprType = GetType(ExprTypeIdx);

					if(CallType->Function.ArgCount > Idx)
					{
						Checker->AutoEnum.Pop();
					}

					if(CallType->Function.ArgCount <= Idx)
					{
						if(ExprTypeIdx == INVALID_TYPE)
						{
							RaiseError(false, *Expr->Call.Args[Idx]->ErrorInfo,
									"Argument to var arg function is of type void.");
						}
						else if(IsUntyped(ExprType))
						{
							if(ExprType->Basic.Flags & BasicFlag_Float)
							{
								ExprTypeIdx = Basic_f32;
								FillUntypedStack(Checker, Basic_f32);
							}
							else
							{
								ExprTypeIdx = Basic_int;
								FillUntypedStack(Checker, Basic_int);
							}
						}
						ArgTypes.Push(ExprTypeIdx);
						continue;
					}
					const type *ArgTMaybeGeneric = GetTypeRaw(CallType->Function.Args[Idx]);
					if(IsGeneric(ArgTMaybeGeneric))
					{
						ArgTypes.Push(ExprTypeIdx);
						continue;
					}

					const type *ExpectType = GetType(CallType->Function.Args[Idx]);
					const type *PromotionType = NULL;
					if(!IsTypeCompatible(ExpectType, ExprType, &PromotionType, true))
					{
						RaiseError(false, *Expr->Call.Args[Idx]->ErrorInfo, "Argument #%d is of incompatible type %s, tried to pass: %s",
								Idx, GetTypeName(ExpectType), GetTypeName(ExprType));
					}
					if(IsUntyped(ExprType))
					{
						if(IsGeneric(ExpectType))
						{
							//FillUntypedStack(Checker, UntypedGetType(ExprType));
						}
						else
						{
							FillUntypedStack(Checker, CallType->Function.Args[Idx]);
						}
					}
					else if(PromotionType)
					{
						node *Arg = Expr->Call.Args[Idx];
						Expr->Call.Args.Data[Idx] = MakeCast(Arg->ErrorInfo, Arg, NULL,
								ExprTypeIdx, CallType->Function.Args[Idx]);
						ExprTypeIdx = CallType->Function.Args[Idx];
					}
					ArgTypes.Push(ExprTypeIdx);
				}
				Expr->Call.ArgTypes = SliceFromArray(ArgTypes);
			}

			Expr->Call.Type = CallTypeIdx;

			bool IsIntrinsic = (CallType->Function.Flags & SymbolFlag_Intrinsic) != 0;
			if(CallType->Function.Flags & SymbolFlag_Generic && !IsIntrinsic)
			{
				symbol *s = GenerateFunctionFromPolymorphicCall(Checker, Expr);
				if(!s)
				{
					Result = Basic_error;
					break;
				}
				const string *FnName = s->Name;

				if(Checker->Module->Name != s->Checker->Module->Name)
				{
					string Name = *FnName;
					FnName = StructToModuleNamePtr(Name, s->Checker->Module->Name);
				}

				Expr->Call.Fn = MakeID(Expr->ErrorInfo, FnName);
				Expr->Call.Type = s->Type;
				CallType = GetType(Expr->Call.Type);
				Assert(CallType->Kind == TypeKind_Function);
				ForArray(Idx, Expr->Call.Args)
				{
					if(CallType->Function.ArgCount <= Idx)
						break;
					if(Expr->Call.Args[Idx]->Type == AST_LAMBDA)
					{
						Checker->AutoEnum.Push(CallType->Function.Args[Idx]);
						AnalyzeExpression(Checker, Expr->Call.Args[Idx]);
						Checker->AutoEnum.Pop();
					}
				}
			}
			if (CallType->Function.Flags & SymbolFlag_Generic && IsIntrinsic)
			{
				dict<u32> DefinedGenerics{};
				symbol *s = FindSymbolFromNode(Checker, Expr->Call.Fn);
				GenericFunctionPolymorphSignature(Checker, DefinedGenerics, Expr, s->Node, s->Type);
			}

			if(Expr->Call.SymName != "")
				IntrinsicCheckFunctionType(Expr);
			Result = GetReturnType(CallType);
		} break;
		case AST_EMBED:
		{
			string File = Checker->File;
			auto b = MakeBuilder();
			int end = File.Size-1;
			for(; end >= 0
					&& File.Data[end] != '/'
					&& File.Data[end] != '\\'
					; --end);
			string Tmp = {File.Data, (size_t)end+1};

			b += Tmp;
			b += *Expr->Embed.FileName;
			string FileName = MakeString(b);
			string Read = ReadEntireFile(FileName);
			if(Read.Data == NULL)
				RaiseError(false, *Expr->ErrorInfo, "Couldn't open #embed_%s file %s", Expr->Embed.IsString ? "str" : "bin", FileName.Data);

			Expr->Embed.Content = Read;
			Result = Expr->Embed.IsString ? Basic_string : GetSliceType(Basic_u8);
		} break;
		case AST_TYPEOF:
		{
			if(!Checker->OutOfRun.IsEmpty())
			{
				auto WasScope = Checker->Scope;
				Checker->Scope = Checker->OutOfRun;

				u32 T = AnalyzeExpression(Checker, Expr->TypeOf.Expression);
				Expr->TypeOf.Type = T;
				Result = Basic_type;

				Checker->Scope = WasScope;
			}
			else
			{
				u32 ExprType = AnalyzeExpression(Checker, Expr->Size.Expression);
				Expr->TypeOf.Type = ExprType;
				Result = Basic_type;
			}
		} break;
		case AST_SIZE:
		{
			u32 ExprType;

			if(!Checker->OutOfRun.IsEmpty())
			{
				auto WasScope = Checker->Scope;
				Checker->Scope = Checker->OutOfRun;

				ExprType = AnalyzeExpression(Checker, Expr->Size.Expression);

				Checker->Scope = WasScope;
			}
			else
			{
				ExprType = AnalyzeExpression(Checker, Expr->Size.Expression);
			}

			if(ExprType == Basic_type)
			{
				Expr->Size.Type = GetTypeFromTypeNode(Checker, Expr->Size.Expression);
			}
			else
			{
				Expr->Size.Type = ExprType;
			}
			Result = Basic_int;
		} break;
		case AST_CAST:
		{
			// @TODO: auto cast
			Assert(Expr->Cast.TypeNode);
			u32 To = GetTypeFromTypeNode(Checker, Expr->Cast.TypeNode);
			FillUntypedStack(Checker, To);
			b32 Failed = false;

			u32 From = AnalyzeExpression(Checker, Expr->Cast.Expression);
			if(From == Basic_error)
			{
				Result = To;
				break;
			}
			if(To == Basic_error)
			{
				Result = To;
				break;
			}
			Assert(To != Basic_error && From != Basic_error);
			const type *ToType = GetType(To);
			const type *FromType = GetType(From);
			if(Expr->Cast.IsBitCast)
			{
				if(IsUntyped(FromType))
				{
					FillUntypedStack(Checker, To);
					FromType = GetType(To);
				}
				auto FromSize = GetTypeSize(FromType);
				auto ToSize = GetTypeSize(ToType);
				if(FromSize != ToSize)
				{
					RaiseError(false, *Expr->ErrorInfo, "Cannot bitcast from type %s with size %d to type %s with size %d, both types must have the same size!", GetTypeName(FromType), FromSize, GetTypeName(ToType), ToSize);
				}
				if(IsCastRedundant(FromType, ToType))
				{
					RaiseError(false, *Expr->ErrorInfo, "Redundant bit_cast is invalid, trying to cast from %s to %s", GetTypeName(FromType), GetTypeName(ToType));
				}

				Expr->Cast.FromType = From;
				Expr->Cast.ToType = To;
				Result = To;
			}
			else
			{
				if(!IsCastValid(FromType, ToType))
				{
					RaiseError(false, *Expr->ErrorInfo, "Cannot cast %s to %s", GetTypeName(FromType), GetTypeName(ToType));
					Failed = true;
				}

				if(!Failed && IsCastRedundant(FromType, ToType))
				{
					*Expr = *Expr->Cast.Expression;
					Result = From;
				}
				else
				{
					Expr->Cast.FromType = From;
					Expr->Cast.ToType = To;
					Result = To;

					if(!Failed && IsUntyped(FromType))
					{
						FillUntypedStack(Checker, To);
						memcpy(Expr, Expr->Cast.Expression, sizeof(node));
					}
				}
			}
		} break;
		case AST_TYPELIST:
		{
			u32 TypeIdx = Basic_error;
			if(Expr->TypeList.TypeNode == NULL)
			{
				for(ssize_t i = ((ssize_t)Checker->AutoEnum.Data.Count)-1; i >= 0; --i)
				{
					const type *T = GetType(Checker->AutoEnum.Data[i]);
					if(T->Kind == TypeKind_Struct || T->Kind == TypeKind_Slice ||
							T->Kind == TypeKind_Array || T->Kind == TypeKind_Vector || IsString(T))
					{
						TypeIdx = Checker->AutoEnum.Data[i];
						break;
					}
				}

				if(TypeIdx == Basic_error)
				{
					RaiseError(false, *Expr->ErrorInfo, "Cannot infer type list type from this expression");
					Result = Basic_error;
					break;
				}
			}
			else
			{
				TypeIdx = GetTypeFromTypeNode(Checker, Expr->TypeList.TypeNode);
				if(TypeIdx == Basic_error)
				{
					Result = Basic_error;
					break;
				}
			}
			Assert(TypeIdx != Basic_error);
			const type *Type = GetType(TypeIdx);
			bool Failed = false;
			u64 MaxElements = 0;
			switch(Type->Kind)
			{
				case TypeKind_Array: 
				MaxElements = Type->Array.MemberCount;
				break;
				case TypeKind_Slice:
				MaxElements = UINT64_MAX;
				break;
				case TypeKind_Struct:
				MaxElements = Type->Struct.Members.Count;
				break;
				case TypeKind_Vector:
				MaxElements = Type->Vector.ElementCount;
				break;

				default:
				{
					if(!IsString(Type))
					{
						RaiseError(false, *Expr->ErrorInfo, "Cannot create a list of type %s, not a struct, array, slice or string", GetTypeName(Type));
						Result = TypeIdx;
						Failed = true;
					}
					else
					{
						MaxElements = 2;
					}
				} break;
			}

			if(Failed)
				break;

			auto IsPotentialAttemptForCStyleParam = [](node *Expression) -> std::tuple<bool, const error_info *> {
				if(Expression->Type == AST_BINARY && Expression->Binary.Left->Type == AST_SELECTOR)
				{
					node *Left = Expression->Binary.Left;
					return {Left->Selector.Operand == NULL, Left->ErrorInfo};
				}
				return {false, NULL};
			};

			enum {
				NS_UNKNOWN,
				NS_NAMED,
				NS_NOT_NAMED,
			} NamedStatus = NS_UNKNOWN;

			ForArray(Idx, Expr->TypeList.Items)
			{
				node *Item = Expr->TypeList.Items[Idx];
				const string *Name = Item->Item.Name;
				if(Name)
				{
					if(NamedStatus == NS_NOT_NAMED)
					{
						RaiseError(false, *Item->ErrorInfo, "Name parameter in a list with an unnamed parameter, mixing is not allowed");
						Failed = true;
						continue;
					}
					NamedStatus = NS_NAMED;
				}
				else
				{
					if(NamedStatus == NS_NAMED)
					{
						auto [IsCStyleAttempt, ErrorInfo] = IsPotentialAttemptForCStyleParam(Item->Item.Expression);
						if(IsCStyleAttempt)
						{
							RaiseError(false, *ErrorInfo, "Named parameters in initializer lists are not prefixed with a dot.");
						}
						else
						{
							RaiseError(false, *Item->ErrorInfo, "Unnamed parameter in a list with a named parameter, mixing is not allowed");
						}
						Failed = true;
						continue;
					}
					NamedStatus = NS_NOT_NAMED;

				}
			}

			if(Failed)
			{
				Result = TypeIdx;
				break;
			}

			if(NamedStatus == NS_NAMED && (Type->Kind == TypeKind_Array || Type->Kind == TypeKind_Slice))
			{
				RaiseError(false, *Expr->ErrorInfo, "Still haven't implemented named array lists");
				Failed = true;
			}

			if(Expr->TypeList.Items.Count == 0 && Type->Kind == TypeKind_Struct &&
					(Type->Struct.Flags & StructFlag_Generic))
			{
				RaiseError(false, *Expr->ErrorInfo, "Cannot 0 initialize generic struct %s", GetTypeName(Type));
				Failed = true;
			}

			if(Failed)
			{
				Result = TypeIdx;
				break;
			}

			array<bool> Filled(8192);
			//u32 ExprTypes[4096*8] = {};
			ForArray(Idx, Expr->TypeList.Items)
			{
				node *Item = Expr->TypeList.Items[Idx];
				const string *NamePtr = Item->Item.Name;
				Assert(Item->Type == AST_LISTITEM);
				u32 WantType = Basic_error;
				int MemberIdx = Idx;
				switch(Type->Kind)
				{
					case TypeKind_Array:
					{
						WantType = Type->Array.Type;
					} break;
					case TypeKind_Slice:
					{
						WantType = Type->Slice.Type;
					} break;
					case TypeKind_Vector:
					{
						if(NamePtr)
						{
							int Found = FindVectorAccessor(*NamePtr, Type, Item->ErrorInfo);
							if(Found == -1)
							{
								Failed = true;
								continue;
							}
							MemberIdx = Found;
						}
						WantType = GetVecElemType(Type);
						switch(Type->Vector.Kind)
						{
							case Vector_Float: WantType = Basic_f32; break;
							case Vector_Int: WantType = Basic_i32; break;
						}
					} break;
					case TypeKind_Struct:
					{
						if(NamePtr)
						{
							string Name = *NamePtr;
							int Found = -1;
							ForArray(MIdx, Type->Struct.Members)
							{
								struct_member Mem = Type->Struct.Members[MIdx];
								if(Mem.ID == Name)
								{
									Found = MIdx;
									break;
								}
							}
							if(Found == -1)
							{
								RaiseError(false, *Item->ErrorInfo, "No member named %s in struct %s",
										Name.Data, GetTypeName(Type));
								Failed = true;
								continue;
							}
							MemberIdx = Found;
						}
						if (MemberIdx < Type->Struct.Members.Count) {
							WantType = Type->Struct.Members[MemberIdx].Type;
						} else {
							WantType = Basic_error;
						}
					} break;
					case TypeKind_Basic:
					{
						Assert(HasBasicFlag(Type, BasicFlag_String));
						int MemberIdx = Idx;
						if(NamePtr)
						{
							string Name = *NamePtr;
							if(Name == STR_LIT("data"))
							{
								MemberIdx = 1;
							}
							else if(Name == STR_LIT("count"))
							{
								MemberIdx = 0;
							}
							else
							{
								RaiseError(false, *Item->ErrorInfo, "No member named %s in string",
										Name.Data);
								Failed = true;
								continue;
							}
						}
						u32 Type = Basic_error;
						if(MemberIdx == 1)
							Type = GetPointerTo(Basic_u8);
						else
							Type = Basic_int;

						WantType = Type;
					} break;
					default: unreachable;
				}

				if(MemberIdx >= MaxElements)
				{
					RaiseError(false, *Item->ErrorInfo, "item at index %d but type only accept %d elements", MemberIdx, MaxElements);
					Failed = true;
					break;
				}

				Checker->AutoEnum.Push(WantType);
				u32 ItemType = AnalyzeExpression(Checker, Item->Item.Expression);
				Checker->AutoEnum.Pop();

				u32 PromotedUntyped = Basic_error;
				switch(Type->Kind)
				{
					case TypeKind_Vector:
					case TypeKind_Slice:
					case TypeKind_Array: 
					{
						Filled[Idx] = true;
						PromotedUntyped = TypeCheckAndPromote(Checker, Expr->ErrorInfo, WantType, ItemType, NULL, &Item->Item.Expression, "Type list expected items of type %s but got incompatible type %s");
					} break;
					case TypeKind_Struct:
					{
						Filled[MemberIdx] = true;
						//ExprTypes[MemberIdx] = ItemType;
						PromotedUntyped = Basic_error;
						if(!IsGeneric(WantType))
							PromotedUntyped = TypeCheckAndPromote(Checker, Item->ErrorInfo, WantType, ItemType, NULL, &Item->Item.Expression, "Struct member in type list is of type %s but the expression is of type %s");
					} break;
					case TypeKind_Basic:
					{
						Assert(HasBasicFlag(Type, BasicFlag_String));

						Filled[MemberIdx] = true;;
						//ExprTypes[MemberIdx] = ItemType;
						PromotedUntyped = TypeCheckAndPromote(Checker, Expr->ErrorInfo, WantType, ItemType, NULL, &Item->Item.Expression, "string type list expected type %s but got %s");
					} break;
					default: unreachable;
				}

				// @Note: Is there a point to this check?
				if(PromotedUntyped != Basic_error)
					FillUntypedStack(Checker, PromotedUntyped);
			}

			if(Failed)
			{
				Result = TypeIdx;
				break;
			}

			if(Type->Kind == TypeKind_Struct)
			{
				if(Type->Struct.Flags & StructFlag_Generic)
				{
					RaiseError(false, *Expr->ErrorInfo, "Cannot initialize generic struct without type arguments!");
					Result = Basic_error;
					break;
				}
				// Check for 0 initializing non nullable pointer
				ForArray(Idx, Type->Struct.Members)
				{
					struct_member Member = Type->Struct.Members[Idx];
					const type *MT = GetType(Member.Type);
					if(MT->Kind == TypeKind_Pointer && (MT->Pointer.Flags & PointerFlag_Optional) == 0 &&
							!Filled[Idx] && (Type->Struct.Flags & StructFlag_Union) == 0)
					{
						RaiseError(false, *Expr->ErrorInfo, "Trying to 0 initialize struct member %s which is a non nullable pointer, to use a struct literal of type %s, specify the member with a valid address.", Member.ID.Data, GetTypeName(Type));
					}
				}
			}
			Filled.Free();
			Expr->TypeList.Type = TypeIdx;
			Result = TypeIdx;
		} break;
		case AST_SELECTOR:
		{
			u32 TypeIdx = Basic_error;
			if(Expr->Selector.Operand)
			{
				TypeIdx = AnalyzeExpression(Checker, Expr->Selector.Operand);
			}
			else
			{
				u32 EnumT = Basic_error;
				for(ssize_t i = ((ssize_t)Checker->AutoEnum.Data.Count)-1; i >= 0; --i)
				{
					const type *T = GetType(Checker->AutoEnum.Data[i]);
					if(T->Kind == TypeKind_Enum)
					{
						EnumT = Checker->AutoEnum.Data[i];
						break;
					}
				}

				if(EnumT == Basic_error)
				{
					RaiseError(false, *Expr->ErrorInfo, "Cannot infer enum type from this expression");
					Result = Basic_error;
					break;
				}

				TypeIdx = EnumT;
			}

			if(TypeIdx == Basic_error)
			{
				Result = Basic_error;
				break;
			}

			u32 DirectTypeIdx = TypeIdx;
			const type *Type = NULL;
			Expr->Selector.SubIndex = -1;
			if(TypeIdx == Basic_module)
			{
				if (Expr->Selector.Operand->Type == AST_ERROR)
				{
					Result = Basic_error;
					break;
				}
				Assert(Expr->Selector.Operand->Type == AST_ID);
				module *M = NULL;
				symbol *s = FindSymbolFromNode(Checker, Expr, &M);
				if(!s)
				{
					const string *ModuleName = Expr->Selector.Operand->ID.Name;
					u32 t = FindType(Checker, Expr->Selector.Member, ModuleName);
					if(t == Basic_error)
					{
						Assert(M);
						RaiseErrorForMissingSymbol(M, *Expr->Selector.Member, Expr->ErrorInfo, false);
						/*
						RaiseError(false, *Expr->ErrorInfo,
								"Cannot find public symbol %s in module %s",
								Expr->Selector.Member->Data, Expr->Selector.Operand->ID.Name->Data);
								*/
						return Basic_error;
					}
					SelectorInfo.insert({Expr, selector_info {SELECT_TYPE, {.ModType = t}}});
					Result = Basic_type;
					Expr->Selector.Type = Basic_type;
				}
				else
				{
					if(DumpingInfo)
					{
						SelectorInfo.insert({Expr, selector_info {SELECT_MOD_GLOBAL, {.ModGlobal = s}}});
					}
					Result = s->Type;
					Expr->Selector.Type = s->Type;
					if(GetType(Result)->Kind == TypeKind_Function)
					{
						Result = GetPointerTo(Result);
					}
				}
			}
			else
			{
				Expr->Selector.Type = TypeIdx;
				Type = GetType(TypeIdx);
				switch(Type->Kind)
				{
					case TypeKind_Vector:
					{
						int Found = FindVectorAccessor(*Expr->Selector.Member, Type, Expr->ErrorInfo);
						if(Found == -1)
						{
							Result = GetVecElemType(Type);
							break;
						}
						Expr->Selector.Index = Found;
						Result = GetVecElemType(Type);
					} break;
					case TypeKind_Basic:
					{
						if(HasBasicFlag(Type, BasicFlag_TypeID))
						{
#if 0
							if(Expr->Selector.Operand->Type != AST_ID)
							{
								RaiseError(*Expr->ErrorInfo, "Invalid `.`! Cannot use selector on a typeid");
							}
							u32 TIdx = FindType(Checker, Expr->Selector.Operand->ID.Name);
#endif
							u32 TIdx = GetTypeFromTypeNode(Checker, Expr);
							if(TIdx == Basic_error)
							{
								RaiseError(false, *Expr->ErrorInfo, "Invalid `.`! Cannot use selector on a typeid");
								Result = Basic_error;
								goto AnalyzeAtomEnd;
							}

							const type *T = GetType(TIdx);
							if(T->Kind != TypeKind_Enum)
							{
								RaiseError(false, *Expr->ErrorInfo, "Invalid `.`! Cannot use selector on a direct type %s", GetTypeName(T));
								Result = TIdx;
								break;
							}

							Result = Basic_error;
							ForArray(Idx, T->Enum.Members)
							{
								if(T->Enum.Members[Idx].Name == *Expr->Selector.Member)
								{
									//Expr->Selector.Operand = NULL;
									Expr->Selector.Index = Idx;
									Expr->Selector.Type = TIdx;
									Result = TIdx;
									break;
								}
							}
							if(Result == Basic_error)
							{
								RaiseError(false, *Expr->ErrorInfo, "No member named %s in enum %s; Invalid `.` selector",
										Expr->Selector.Member->Data, GetTypeName(T));
								Result = TIdx;
							}
						}
						else if(IsString(Type))
						{
							if(*Expr->Selector.Member == STR_LIT("count"))
							{
								Expr->Selector.Index = 0;
								Result = Basic_int;
							}
							else if(*Expr->Selector.Member == STR_LIT("data"))
							{
								Expr->Selector.Index = 1;
								Result = GetPointerTo(Basic_u8);
							}
							else
							{
								RaiseError(false, *Expr->ErrorInfo, "Only .data and .count can be accessed on a string");
								Result = Basic_error;
							}
						}
						else
						{
							if(TypeIdx == Basic_error && HasErroredOut())
							{}
							else
								RaiseError(false, *Expr->ErrorInfo, "Cannot use `.` selector operator on %s", GetTypeName(Type));
							Result = TypeIdx;;
						}
					} break;
					case TypeKind_Slice:
					{
ANALYZE_SLICE_SELECTOR:
						if(*Expr->Selector.Member == STR_LIT("count"))
						{
							Expr->Selector.Index = 0;
							Result = Basic_int;
						}
						else if(*Expr->Selector.Member == STR_LIT("data"))
						{
							Expr->Selector.Index = 1;
							Result = GetPointerTo(Type->Slice.Type);
						}
						else
						{
							RaiseError(false, *Expr->ErrorInfo, "Only .count and .data can be accessed on this type");
							Result = Basic_error;
						}
					} break;
					case TypeKind_Enum:
					{
						Result = Basic_error;
						ForArray(Idx, Type->Enum.Members)
						{
							if(Type->Enum.Members[Idx].Name == *Expr->Selector.Member)
							{
								Expr->Selector.Index = Idx;
								Result = TypeIdx;
								break;
							}
						}
						if(Result == Basic_error)
						{
							RaiseError(false, *Expr->ErrorInfo, "No member named %s in enum %s; Invalid `.` selector",
									Expr->Selector.Member->Data, GetTypeName(Type));
							Result = TypeIdx;
						}
						else if(DumpingInfo)
						{
							SelectorInfo.insert({Expr, selector_info {SELECT_TYPE, {.ModType = DirectTypeIdx}}});
						}
					} break;
					case TypeKind_Pointer:
					{

						const type *Pointed = NULL;
						if(Type->Pointer.Pointed != INVALID_TYPE)
						{
							DirectTypeIdx = Type->Pointer.Pointed;
							Pointed = GetType(Type->Pointer.Pointed);
						}
						if(!Pointed || (Pointed->Kind != TypeKind_Struct && Pointed->Kind != TypeKind_Slice))
						{
							RaiseError(false, *Expr->ErrorInfo, "Cannot use `.` selector operator on a pointer that doesn't directly point to a struct. %s",
									GetTypeName(Type));
							Result = Basic_error;
							goto AnalyzeAtomEnd;
						}

						Type = Pointed;
						if(Pointed->Kind == TypeKind_Slice)
							goto ANALYZE_SLICE_SELECTOR;
					} // fallthrough
					case TypeKind_Struct:
					{
						Result = Basic_error;
						ForArray(Idx, Type->Struct.Members)
						{
							if(Type->Struct.Members[Idx].ID == *Expr->Selector.Member)
							{
								Expr->Selector.Index = Idx;
								Result = Type->Struct.Members[Idx].Type;
								break;
							}
						}
						if(Result == Basic_error)
						{
							if(Type->Struct.SubType != INVALID_TYPE)
							{
								const type *Sub = GetType(Type->Struct.SubType);
								ForArray(Idx, Sub->Struct.Members)
								{
									if(Sub->Struct.Members[Idx].ID == *Expr->Selector.Member)
									{
										Expr->Selector.Index = 0;
										Expr->Selector.SubIndex = Idx;
										Result = Sub->Struct.Members[Idx].Type;
										break;
									}
								}
							}

							if(Result == Basic_error)
							{
								node *Fn = TryResolveSelfFunction(TypeIdx, *Expr->Selector.Member);
								if (Fn)
								{
									Assert(Fn->Type == AST_FN);
									Result = Fn->Fn.TypeIdx;
									Expr->Selector.Index = -2;
								}
							}

							if(Result == Basic_error)
							{
								RaiseError(false, *Expr->ErrorInfo,
										"No member named %s in struct %s; Invalid `.` selector",
										Expr->Selector.Member->Data, GetTypeName(Type));
							}
						}

						if(Result != Basic_error && DumpingInfo)
						{
							SelectorInfo.insert({Expr, selector_info {SELECT_TYPE, {.ModType = DirectTypeIdx}}});
						}
					} break;
					default:
					{
						if(TypeIdx == Basic_error && HasErroredOut())
						{}
						else
							RaiseError(false, *Expr->ErrorInfo, "Cannot use `.` selector operator on %s",
									GetTypeName(Type));
						Result = TypeIdx;
					} break;
				}
			}
		} break;
		case AST_INDEX:
		{
			u32 OperandTypeIdx = AnalyzeExpression(Checker, Expr->Index.Operand);
			const type *OperandType = GetType(OperandTypeIdx);

			switch(OperandType->Kind)
			{
				case TypeKind_Pointer:
				{
					if(OperandType->Pointer.Pointed == INVALID_TYPE)
					{
						RaiseError(false, *Expr->ErrorInfo, "Cannot index opaque pointer.");
						Result = Basic_error;
						goto AnalyzeAtomEnd;
					}
					const type *Pointed = GetType(OperandType->Pointer.Pointed);
					if(Pointed->Kind == TypeKind_Function)
					{
						RaiseError(false, *Expr->ErrorInfo, "Cannot index function pointer.");
						Result = Basic_error;
						goto AnalyzeAtomEnd;
					}
					Result = OperandType->Pointer.Pointed;
				} break;
				case TypeKind_Array:
				{
					Result = OperandType->Array.Type;
				} break;
				case TypeKind_Slice:
				{
					Result = OperandType->Slice.Type;
				} break;
				case TypeKind_Basic:
				{
					if(IsString(OperandType))
					{
						Result = Basic_u8;
					}
					else
					{
						RaiseError(false, *Expr->ErrorInfo, "Cannot index type %s.", GetTypeName(OperandType));
						Result = OperandTypeIdx;
					}
				} break;
				default:
				{
					RaiseError(false, *Expr->ErrorInfo, "Cannot index type %s.", GetTypeName(OperandType));
					Result = OperandTypeIdx;
				} break;
			}
			FillUntypedStack(Checker, Result);

			u32 ExprTypeIdx = AnalyzeExpression(Checker, Expr->Index.Expression);
			const type *ExprType = GetType(ExprTypeIdx);
			if (ExprType->Kind == TypeKind_Enum)
			{
				ExprTypeIdx = ExprType->Enum.Type;
				ExprType = GetType(ExprTypeIdx);
			}
			if(ExprType->Kind != TypeKind_Basic || (ExprType->Basic.Flags & BasicFlag_Integer) == 0)
			{
				RaiseError(false, *Expr->ErrorInfo, "Indexing expression needs to be of an integer type.");
			}
			if(IsUntyped(ExprType))
			{
				FillUntypedStack(Checker, Basic_int);
				ExprTypeIdx = Basic_int;
			}

			Expr->Index.OperandType = OperandTypeIdx;
			Expr->Index.IndexedType = Result;
			Expr->Index.IndexExprType = ExprTypeIdx;
		} break;
		case AST_CHARLIT:
		{
			if((Expr->CharLiteral.C & 0xFF) == Expr->CharLiteral.C)
			{
				Result = Basic_u8;
			}
			else
			{
				Result = Basic_u32;
			}
		} break;
		case AST_CONSTANT:
		{
			if(Expr->Constant.Value.Type == const_type::Aggr)
			{
				if(!Checker->AutoEnum.IsEmpty())
				{
					u32 Ti = Checker->AutoEnum.Peek();
					const type *T = GetType(Ti);
					if(T->Kind == TypeKind_Struct || T->Kind == TypeKind_Slice || T->Kind == TypeKind_Array)
					{
						Result = Ti;
						Expr->Constant.Type = Result;
						break;
					}
				}
				RaiseError(false, *Expr->ErrorInfo, "Invalid constant, cannot determine type");
				Result = Basic_error;
				break;
			}
			Expr->Constant.Type = GetConstantType(Expr->Constant.Value);
			switch (Expr->Constant.Value.Type)
			{
				case const_type::Integer:
				{
					Checker->UntypedStack.Push(&Expr->Constant.Type);
				} break;
				case const_type::Float:
				{
					Checker->UntypedStack.Push(&Expr->Constant.Type);
				} break;
				default: break;
			}
			Result = Expr->Constant.Type;
		} break;
		case AST_FN:
		{
			symbol *Sym = AnalyzeFunctionDecl(Checker, Expr);
			if(!Sym)
			{
				Result = Basic_error;
				break;
			}
			if(IsGeneric(Expr->Fn.TypeIdx))
			{
				RaiseError(false, *Expr->ErrorInfo, "Lambdas cannot be generic");
				return Basic_error;
			}
			AnalyzeFunctionBody(Checker, Expr->Fn.Body, Expr, Sym->Type);
			return GetPointerTo(Sym->Type);
		} break;
		case AST_PTRTYPE:
		{
			Expr->PointerType.Analyzed = GetTypeFromTypeNode(Checker, Expr);
			Result = Basic_type;
		} break;
		case AST_ARRAYTYPE:
		{
			Expr->ArrayType.Analyzed = GetTypeFromTypeNode(Checker, Expr);
			Result = Basic_type;
		} break;
		case AST_GENSTRUCTTYPE:
		{
			Expr->GenericStructType.Analyzed = GetTypeFromTypeNode(Checker, Expr);
			Result = Basic_type;
		} break;
		default:
		{
			LDEBUG("TYPE: %d", Expr->Type);
			Assert(false);
		} break;
	}

AnalyzeAtomEnd:
	return Result;
}

u32 AnalyzeUnary(checker *Checker, node *Expr)
{
	switch(Expr->Type)
	{
		case AST_UNARY:
		{
			u32 Result = Basic_error;
			switch(Expr->Unary.Op)
			{
				case T_MINUS:
				{
					u32 TypeIdx = AnalyzeExpression(Checker, Expr->Unary.Operand);
					const type *T = GetType(TypeIdx);
					if(!HasBasicFlag(T, BasicFlag_Integer) && !HasBasicFlag(T, BasicFlag_Float))
					{
						RaiseError(false, *Expr->ErrorInfo, "Unary `-` can only be used on integers and floats, but here it is used on %s",
								GetTypeName(T));
					}
					if(HasBasicFlag(T, BasicFlag_Unsigned))
					{
						RaiseError(false, *Expr->ErrorInfo, "Cannot use a unary `-` on an unsigned type %s", GetTypeName(T));
					}
					Expr->Unary.Type = TypeIdx;

					Result = TypeIdx;
				} break;
				case T_MMIN:
				case T_PPLUS:
				{
					const char *op = "incremented";
					if(Expr->Unary.Op == T_MMIN)
						op = "decremented";
					if(!IsLHSAssignable(Checker, Expr->Unary.Operand))
					{
						RaiseError(false, *Expr->ErrorInfo, "Expression cannot be %s.", op);
					}
					u32 T = AnalyzeExpression(Checker, Expr->Unary.Operand);
					if(!HasBasicFlag(GetType(T), BasicFlag_Integer) && GetType(T)->Kind != TypeKind_Pointer)
					{
						RaiseError(false, *Expr->ErrorInfo, "Operator can only be used on integers and pointers, but expression is of type %s.", GetTypeName(T));
					}
					Expr->Unary.Type = T;
					Result = T;
				} break;
				case T_BANG:
				{
					AnalyzeBooleanExpression(Checker, &Expr->Unary.Operand);
					Expr->Unary.Type = Basic_bool;
					Result = Basic_bool;
				} break;
				case T_BITNOT:
				{
					u32 TypeIdx = AnalyzeExpression(Checker, Expr->Unary.Operand);
					const type *T = GetType(TypeIdx);
					if(!HasBasicFlag(T, BasicFlag_Integer) && T->Kind != TypeKind_Enum)
					{
						RaiseError(false, *Expr->ErrorInfo, "Unary `~` can only be used on integers, attempt to use it on type %s is invalid", GetTypeName(T));
					}
					Expr->Unary.Type = TypeIdx;
					Result = TypeIdx;
				} break;
				case T_QMARK:
				{
					u32 PointerIdx = AnalyzeExpression(Checker, Expr->Unary.Operand);
					const type *Pointer = GetType(PointerIdx);
					if(PointerIdx == Basic_type)
					{
						u32 OptionalType = GetTypeFromTypeNode(Checker, Expr->Unary.Operand);
						const type *Opt = GetType(OptionalType);
						if(Opt->Kind != TypeKind_Pointer)
						{
							RaiseError(false, *Expr->ErrorInfo, "Cannot declare optional non pointer type: %s", GetTypeName(Opt));
							return Basic_type;
						}
						Assert(Expr->Unary.Operand->Type == AST_PTRTYPE);
						Expr->Unary.Operand->PointerType.Analyzed = GetOptional(GetType(Expr->Unary.Operand->PointerType.Analyzed));
						Expr->Unary.Operand->PointerType.Flags |= PointerFlag_Optional;
						*Expr = *Expr->Unary.Operand;
						// @Note: Early return
						return Basic_type;
					}
					if(Pointer->Kind != TypeKind_Pointer)
					{
						RaiseError(false, *Expr->ErrorInfo, "Cannot use ? operator on non pointer type %s", GetTypeName(Pointer));
						Result = PointerIdx;
					}

					// @TODO: Getting rid of this in favor of flow typing!
					// Right now it just does nothing so make it raise an error in the future to remove it
					if(Result == Basic_error)
						Result = PointerIdx;

				} break;
				case T_PTR:
				{
					// @Note: here to prevent an expression of the type of
					// 2.0 * *fptr from corrupting the untyped stack
					// Vasko - 07/13/2026
					auto SaveStack = Checker->UntypedStack;
					Checker->UntypedStack = {};

					u32 PointerIdx = AnalyzeExpression(Checker, Expr->Unary.Operand);

					for(auto t : Checker->UntypedStack.Data)
					{
						SaveStack.Push(t);
					}
					Checker->UntypedStack = SaveStack;

					const type *Pointer = GetType(PointerIdx);
					if(PointerIdx == Basic_type)
					{
						*Expr = *MakePointerType(Expr->ErrorInfo, Expr->Unary.Operand);
						Expr->PointerType.Analyzed = GetTypeFromTypeNode(Checker, Expr);
						// @Note: Early return
						return Basic_type;
					}

					if(Pointer->Kind != TypeKind_Pointer)
					{
						RaiseError(false, *Expr->ErrorInfo, "Cannot derefrence operand. It's not a pointer");
						Result = PointerIdx;
						break;
					}
					if(Pointer->Pointer.Pointed == INVALID_TYPE)
					{
						RaiseError(false, *Expr->ErrorInfo, "Cannot derefrence opaque pointer");
						Result = Basic_error;
						break;
					}
					Expr->Unary.Type = Pointer->Pointer.Pointed;
					Result = Pointer->Pointer.Pointed;
				} break;
				case T_ADDROF:
				{
					u32 Pointed = AnalyzeExpression(Checker, Expr->Unary.Operand);
					if(!IsLHSAssignable(Checker, Expr->Unary.Operand) && Expr->Unary.Operand->Type != AST_TYPELIST)
					{
						RaiseError(false, *Expr->ErrorInfo, "Cannot take address of operand");
					}
					Expr->Unary.Type = GetPointerTo(Pointed);
					Result = Expr->Unary.Type;
				} break;
				default: unreachable;
			}
			if(IsUntyped(Expr->Unary.Type))
				Checker->UntypedStack.Push(&Expr->Unary.Type);
			return Result;
		} break;
		default:
		{
			return AnalyzeAtom(Checker, Expr);
		} break;
	}
}

promotion_description PromoteType(const type *Promotion, const type *Left, const type *Right, u32 LeftIdx, u32 RightIdx)
{
	Assert(Promotion);
	promotion_description Result = {};
	if(Promotion == Left)
	{
		Result.From  = RightIdx;
		Result.FromT = Right;
		Result.To = LeftIdx;
		Result.ToT = Left;

	}
	else if(Promotion == Right)
	{
		Result.From = LeftIdx;
		Result.FromT = Left;
		Result.To = RightIdx;
		Result.ToT = Right;
	}
	else
		Assert(false);
	return Result;
}

node *OverwriteOpEqExpression(node *Expr, char Op)
{
	u32 Type = Expr->Binary.ExpressionType;
	node *NewOp = MakeBinary(Expr->ErrorInfo, Expr->Binary.Left, Expr->Binary.Right, (token_type)Op);
	node *NewEq = MakeBinary(Expr->ErrorInfo, Expr->Binary.Left, NewOp, (token_type)'=');
	NewOp->Binary.ExpressionType = Type;
	NewEq->Binary.ExpressionType = Type;
	memcpy(Expr, NewEq, sizeof(node));
	return NewOp;
}

u32 TypeCheckAndPromote(checker *Checker, const error_info *ErrorInfo, u32 Left, u32 Right, node **LeftNode, node **RightNode, const char *ErrorFmt)
{
	u32 Result = Left;

	b32 IsAssignment = LeftNode == NULL;
	const type *LeftType  = GetType(Left);
	const type *RightType = GetType(Right);
	if(LeftType->Kind == TypeKind_Enum)
	{
		Left = LeftType->Enum.Type;
		LeftType  = GetType(Left);
	}
	if(RightType->Kind == TypeKind_Enum)
	{
		Right = RightType->Enum.Type;
		RightType  = GetType(Right);
	}
	const type *Promotion = NULL;
	if(!IsTypeCompatible(LeftType, RightType, &Promotion, IsAssignment))
	{
TYPE_ERR:
		RaiseError(false, *ErrorInfo, ErrorFmt,
				GetTypeName(LeftType), GetTypeName(RightType));
		return Left;
	}
	if(Promotion)
	{
		promotion_description Promote = PromoteType(Promotion, LeftType, RightType, Left, Right);

		if(!IsUntyped(Promote.FromT))
		{
			if(Promote.FromT == LeftType)
			{
				if(IsAssignment)
					goto TYPE_ERR;
				*LeftNode  = MakeCast(ErrorInfo, *LeftNode, NULL, Promote.From, Promote.To);
			}
			else
			{
				*RightNode = MakeCast(ErrorInfo, *RightNode, NULL, Promote.From, Promote.To);
			}
		}
		else
		{
			FillUntypedStack(Checker, Promote.To);
		}
		Result = Promote.To;
	}

	return Result;
}

u32 AnalyzeExpression(checker *Checker, node *Expr)
{
	if(Expr->Type == AST_BINARY)
	{
		u32 Left  = Basic_error;
		u32 Right = Basic_error;
		if(Expr->Binary.Op == T_LAND || Expr->Binary.Op == T_LOR)
		{
			Left = AnalyzeBooleanExpression(Checker, &Expr->Binary.Left);
			Right = AnalyzeBooleanExpression(Checker, &Expr->Binary.Right);
			Left = Basic_bool;
			Right = Basic_bool;
			Expr->Binary.ExpressionType = Basic_bool;
		}
		else
		{
			Left  = AnalyzeExpression(Checker, Expr->Binary.Left);

			Checker->AutoEnum.Push(Left);
			Right = AnalyzeExpression(Checker, Expr->Binary.Right);
			Checker->AutoEnum.Pop();

			Expr->Binary.ExpressionType = Left;
		}

		const type *LeftType = GetType(Left);
		const type *RightType = GetType(Right);

		if(!CanTypePerformBinExpression(LeftType, Expr->Binary.Op))
		{
			RaiseError(false, *Expr->ErrorInfo, "Cannot perform a binary %s with %s",
					GetTokenName(Expr->Binary.Op), GetTypeName(LeftType));
			return Left;
		}

		if(!CanTypePerformBinExpression(RightType, Expr->Binary.Op))
		{
			RaiseError(false, *Expr->ErrorInfo, "Cannot perform a binary %s with %s",
					GetTokenName(Expr->Binary.Op), GetTypeName(RightType));
			return Left;
		}

		// @TODO: Check how type checking and casting here works with +=, -=, etc... substitution
		u32 Promoted;
		const type *X = OneIsXAndTheOtherY(LeftType, RightType, TypeKind_Pointer, TypeKind_Basic);
		if(X)
		{
			token_type T = Expr->Binary.Op;
			if(T != '+' && T != '-' && T != T_PEQ && T != T_MEQ)
			{
				RaiseError(false, *Expr->ErrorInfo, "Invalid operator between pointer and basic type");
				return Basic_error;
			}
			if(X->Pointer.Pointed == INVALID_TYPE)
			{
				RaiseError(false, *Expr->ErrorInfo, "Cannot perform pointer arithmetic on an opaque pointer");
			}
		}


		if(Expr->Binary.Op != '=')
			Promoted = TypeCheckAndPromote(Checker, Expr->ErrorInfo, Left, Right, &Expr->Binary.Left, &Expr->Binary.Right,  "Cannot perform binary expression with types.\nLeft: %s\nRight: %s");
		else
			Promoted = TypeCheckAndPromote(Checker, Expr->ErrorInfo, Left, Right, NULL, &Expr->Binary.Right, "Cannot assign to type %s from type %s");

		u32 Result = Promoted;
		switch(Expr->Binary.Op)
		{
			case T_SLEQ:
			case T_SREQ:
			case T_PEQ:
			case T_MEQ:
			case T_TEQ:
			case T_DEQ:
			case T_MODEQ:
			case T_ANDEQ:
			case T_XOREQ:
			case T_OREQ:
			case T_EQ:
			{
				if(!IsLHSAssignable(Checker, Expr->Binary.Left))
					RaiseError(false, *Expr->ErrorInfo, "Left-hand side of assignment is not assignable");
				if(Promoted == Right && Promoted != Left)
				{
					RaiseError(false, *Expr->ErrorInfo, "Incompatible types in assignment expression!\n"
							"Right-hand side doesn't fit in the left-hand side");
				}
			} break;

			case T_LESS:
			case T_GREAT:
			case T_NEQ:
			case T_GEQ:
			case T_LEQ:
			case T_EQEQ:
			case T_LOR:
			case T_LAND:
			{
				if(LeftType->Kind == TypeKind_Array)
					Result = GetArrayType(Basic_bool, LeftType->Array.MemberCount);
				else
					Result = Basic_bool;
			} break;
			default:
			{
			} break;
		}


		node *BinaryExpression = Expr;
		switch(Expr->Binary.Op)
		{
			case T_SLEQ:
			{
				BinaryExpression = OverwriteOpEqExpression(Expr, T_SLEFT);
			} break;
			case T_SREQ:
			{
				BinaryExpression = OverwriteOpEqExpression(Expr, T_SRIGHT);
			} break;
			case T_PEQ:
			{
				BinaryExpression = OverwriteOpEqExpression(Expr, '+');
			} break;
			case T_MEQ:
			{
				BinaryExpression = OverwriteOpEqExpression(Expr, '-');
			} break;
			case T_TEQ:
			{
				OverwriteOpEqExpression(Expr, '*');
			} break;
			case T_DEQ:
			{
				OverwriteOpEqExpression(Expr, '/');
			} break;
			case T_MODEQ:
			{
				OverwriteOpEqExpression(Expr, '%');
			} break;
			case T_ANDEQ:
			{
				OverwriteOpEqExpression(Expr, '&');
			} break;
			case T_XOREQ:
			{
				OverwriteOpEqExpression(Expr, '^');
			} break;
			case T_OREQ:
			{
				OverwriteOpEqExpression(Expr, '|');
			} break;

			default: {} break;
		}


		if(LeftType->Kind == TypeKind_Pointer && HasBasicFlag(RightType, BasicFlag_Integer))
		{
			Assert(BinaryExpression->Type == AST_BINARY);
			if(BinaryExpression->Binary.Op != '+' && BinaryExpression->Binary.Op != '-')
			{
				RaiseError(false, *BinaryExpression->ErrorInfo, "Invalid binary op between pointer and integer!\n"
						"Only + and - are allowed, got `%s`", GetTokenName(BinaryExpression->Binary.Op));
				return Basic_error;
			}

			if(BinaryExpression->Binary.Right->Type == AST_CAST && GetType(BinaryExpression->Binary.Right->Cast.ToType)->Kind == TypeKind_Pointer)
			{
				BinaryExpression->Binary.Right = BinaryExpression->Binary.Right->Cast.Expression;
			}

			if(BinaryExpression->Binary.Op == '-')
			{
				BinaryExpression->Binary.Right = MakeUnary(BinaryExpression->ErrorInfo, BinaryExpression->Binary.Right, T_MINUS);
				BinaryExpression->Binary.Right->Unary.Type = Right;
				if(IsUntyped(RightType))
					BinaryExpression->Binary.Right->Unary.Type = Basic_int;
			}
			node *OverwriteIndex = MakeIndex(BinaryExpression->ErrorInfo,
					BinaryExpression->Binary.Left, BinaryExpression->Binary.Right);
			OverwriteIndex->Index.OperandType = Left;
			OverwriteIndex->Index.IndexedType = LeftType->Pointer.Pointed;
			OverwriteIndex->Index.ForceNotLoad = true;

			memcpy(BinaryExpression, OverwriteIndex, sizeof(node));
		}
		else if(LeftType->Kind == TypeKind_Pointer && RightType->Kind == TypeKind_Pointer && BinaryExpression->Binary.Op == '-')
		{
			if(LeftType->Pointer.Pointed != RightType->Pointer.Pointed)
			{
				const char *LeftName = LeftType->Pointer.Pointed == INVALID_TYPE ? "void" : GetTypeName(LeftType->Pointer.Pointed);
				const char *RightName = RightType->Pointer.Pointed == INVALID_TYPE ? "void" : GetTypeName(RightType->Pointer.Pointed);
				RaiseError(false, *Expr->ErrorInfo, "Cannot do a pointer diff between 2 pointers of different types %s and %s",
						LeftName, RightName);
			}
			node *OverwritePtrDiff = MakePointerDiff(BinaryExpression->ErrorInfo,
					BinaryExpression->Binary.Left, BinaryExpression->Binary.Right, Left);

			memcpy(BinaryExpression, OverwritePtrDiff, sizeof(node));
			Result = Basic_int;
		}
		else
		{
			Expr->Binary.ExpressionType = Promoted;
		}

		if(IsUntyped(Expr->Binary.ExpressionType))
			Checker->UntypedStack.Push(&Expr->Binary.ExpressionType);

		return Result;
	}
	else
	{
		return AnalyzeUnary(Checker, Expr);
	}
}

void AddVariable(checker *Checker, const error_info *ErrorInfo, u32 Type, const string *ID, node *Node, u32 Flags)
{
	Assert(ID);
	if(*ID == "_")
		return;

	if((Flags & SymbolFlag_Shadow) == 0)
	{
		scope *scope = Checker->Scope.TryPeek();
		if(scope)
		{
			const symbol *s = scope->Symbols.GetUnstablePtr(*ID);
			if(s)
			{
				RaiseError(false, *ErrorInfo,
						"Redeclaration of variable %s.\n",
						//"If this is intentional mark it as a shadow like this:\n\t#shadow %s := 0;",
						ID->Data);
				return;
			}
		}
	}
	symbol Symbol;
	Symbol.Node    = Node;
	Symbol.Name    = ID;
	Symbol.Type    = Type;
	Symbol.Flags   = Flags;
	Symbol.Checker = Checker;

	if((Flags & SymbolFlag_Function) == 0)
	{
		const type *Ptr = GetType(Type);
		if(Ptr->Kind == TypeKind_Function)
		{
			Symbol.Type = GetPointerTo(Type);
		}
	}

	Assert(Checker->Scope.TryPeek());
	bool Success = Checker->Scope.Peek()->Symbols.Add(*ID, Symbol);
	Assert(Success);
}

u32 AnalyzeDeclerations(checker *Checker, node *Node, b32 NoAdd = false)
{
	Assert(Node->Type == AST_DECL);
	//const string *ID = Node->Decl.ID;
	u32 Type = GetTypeFromTypeNode(Checker, Node->Decl.Type);
	if(Node->Decl.Expression)
	{
		if(Type != Basic_error)
			Checker->AutoEnum.Push(Type);

		u32 ExprType = AnalyzeExpression(Checker, Node->Decl.Expression);
		if(Node->Decl.Flags & SymbolFlag_LocalStatic)
		{
			if(!IsConstant(Checker, Node->Decl.Expression))
			{
				RaiseError(false, *Node->Decl.Expression->ErrorInfo,
						"Expression for #static variable must be constant!");
			}
		}

		if(Type != Basic_error)
			Checker->AutoEnum.Pop();

		if(ExprType == INVALID_TYPE)
		{
			RaiseError(false, *Node->ErrorInfo, "Expression does not give a value for the assignment");
			return Basic_error;
		}
		const type *ExprTypePointer = GetType(ExprType);

		if(Type != Basic_error)
		{
			const type *TypePointer = GetType(Type);
			const type *Promotion = NULL;
			if(!IsTypeCompatible(TypePointer, ExprTypePointer, &Promotion, true))
			{
				RaiseError(false, *Node->ErrorInfo, "Cannot assign expression of type %s to variable of type %s",
						GetTypeName(ExprTypePointer), GetTypeName(TypePointer));
				Promotion = NULL;
			}
			if(Promotion)
			{
				if(!IsUntyped(ExprTypePointer))
				{
					Node->Decl.Expression = MakeCast(Node->ErrorInfo, Node->Decl.Expression, NULL, ExprType, Type);
				}
				else
				{
					FillUntypedStack(Checker, Type);
				}
			}
		}
		else
		{
			Type = ExprType;
		}
	}
	else
	{
		if(Type == Basic_error && Node->Decl.Type == nullptr)
		{
			RaiseError(false, *Node->ErrorInfo, "Expected either type or expression in variable declaration");
		}
	}

	const type *T = GetType(Type);
	if(IsUntyped(T))
	{
		// @TODO: This being signed integer could result in some problems
		// like:
		// Foo := 0xFF_FF_FF_FF;
		// Bar := @i32 Foo;
		// This also happens in the AST_SWITCH type checking
		Type = UntypedGetType(T);
		FillUntypedStack(Checker, Type);
	}
	if(T->Kind == TypeKind_Function)
	{
		Type = GetPointerTo(Type);
		T = GetType(Type);
	}
	Node->Decl.TypeIndex = Type;
	if(IsFnOrPtr(T))
		Node->Decl.Flags |= SymbolFlag_Function;

	if(Node->Decl.LHS->Type == AST_LIST)
	{
		if(T->Kind != TypeKind_Struct || (T->Struct.Flags & StructFlag_FnReturn) == 0)
		{
			// @TODO: This shouldn't be an error
			// a, b := 10;
			// should just give both the value 10
			RaiseError(false, *Node->ErrorInfo,
					"Left-hand side is a declaration list but right-hand does not yield multiple values");
			return Basic_error;
		}
		if(Node->Decl.LHS->List.Nodes.Count != T->Struct.Members.Count)
		{
			const char *l = "values";
			if(Node->Decl.LHS->List.Nodes.Count == 1)
				l = "value";
			RaiseError(false, *Node->ErrorInfo, "Left-hand side expects %d %s but right-hand side gives %d", Node->Decl.LHS->List.Nodes.Count, l, T->Struct.Members.Count);
			return Basic_error;
		}
		slice<node *> Nodes = Node->Decl.LHS->List.Nodes;
		uint At = 0;
		For(Nodes)
		{
			if((*it)->Type != AST_ID)
			{
				RaiseError(false, *(*it)->ErrorInfo,
						"Only identifiers are allowed in the left-hand side list of declaration");
			}
			else if(!NoAdd)
			{
				AddVariable(Checker, (*it)->ErrorInfo, T->Struct.Members[At++].Type, (*it)->ID.Name, Node, Node->Decl.Flags);
			}
		}
	}
	else if(Node->Decl.LHS->Type == AST_ID)
	{
		if(T->Kind == TypeKind_Struct && T->Struct.Flags & StructFlag_FnReturn)
		{
			RaiseError(false, *Node->ErrorInfo,
					"Right-hand side of expression gives multiple values but left-hand side handles only 1");
			NoAdd = true;
		}

		if(!NoAdd)
		{
			AddVariable(Checker, Node->ErrorInfo, Type, Node->Decl.LHS->ID.Name, Node, Node->Decl.Flags);
		}
	}
	else
	{
		// @NOTE: I don't think there is any way to get here
		RaiseError(false, *Node->ErrorInfo, "Invalid left-hand side of declaration");
	}


	return Type;
}

void AnalyzeInnerBody(checker *Checker, slice<node *> Body)
{
	for(int Idx = 0; Idx < Body.Count; ++Idx)
	{
		AnalyzeNode(Checker, Body[Idx]);
	}
	CheckBodyForUnreachableCode(Body);
}

u32 AnalyzeBooleanExpression(checker *Checker, node **NodePtr)
{
	node *Node = *NodePtr;
	u32 ExprTypeIdx = AnalyzeExpression(Checker, Node);
	const type *ExprType = GetType(ExprTypeIdx);
	if(ExprType->Kind != TypeKind_Basic && ExprType->Kind != TypeKind_Pointer && ExprType->Kind != TypeKind_Enum)
	{
		RaiseError(false, *Node->ErrorInfo, "Expected boolean type for condition expression, got %s.",
				GetTypeName(ExprType));
		return Basic_bool;
	}
	if(IsString(ExprType))
	{
		string CountMem = STR_LIT("count");
		node *Selector = MakeSelector(Node->ErrorInfo, Node, DupeType(CountMem, string));
		Selector->Selector.Index = 0;
		Selector->Selector.Type = Basic_string;

		const_value ZeroValue = {};
		ZeroValue.Type = const_type::Integer;
		node *Zero = MakeConstant(Node->ErrorInfo, ZeroValue);
		Zero->Constant.Type = Basic_int;
		*NodePtr = MakeBinary(Node->ErrorInfo, Selector, Zero, T_NEQ);

	}
	else if(ExprType->Kind == TypeKind_Enum)
	{
		const_value ZeroValue = {};
		ZeroValue.Type = const_type::Integer;
		node *Zero = MakeConstant(Node->ErrorInfo, ZeroValue);
		Zero->Constant.Type = ExprTypeIdx;
		*NodePtr = MakeBinary(Node->ErrorInfo, Node, Zero, T_NEQ);
	}
	else if(ExprType->Kind == TypeKind_Basic && ((ExprType->Basic.Flags & BasicFlag_Boolean) == 0))
	{
		const_value ZeroValue = {};
		ZeroValue.Type = const_type::Integer;
		node *Zero = MakeConstant(Node->ErrorInfo, ZeroValue);
		Zero->Constant.Type = ExprTypeIdx;
		if(IsUntyped(ExprTypeIdx))
		{
			Checker->UntypedStack.Push(&Zero->Constant.Type);
		}
		*NodePtr = MakeBinary(Node->ErrorInfo, Node, Zero, T_NEQ);
	}
	else if(ExprType->Kind == TypeKind_Pointer)
	{
		node *Null = MakeReserve(Node->ErrorInfo, reserved::Null);
		Null->Reserved.Type = NULLType;
		*NodePtr = MakeBinary(Node->ErrorInfo, Node, Null, T_NEQ);
	}
	return ExprTypeIdx;
}

void AnalyzeIf(checker *Checker, node *Node)
{
	Checker->Scope.Push(AllocScope(Node, Checker->Scope.TryPeek()));

	AnalyzeBooleanExpression(Checker, &Node->If.Expression);
	slice<node *> IfBody = SliceFromArray(Node->If.Body); 
	AnalyzeInnerBody(Checker, IfBody);

	const error_info *ErrorInfo = Node->ErrorInfo;
	if (Node->If.Body.Count != 0)
		ErrorInfo = Node->If.Body.Last()->ErrorInfo;

	PopScope(Checker, ErrorInfo);

	if(Node->If.Else.IsValid())
	{
		Assert(Node->If.Else.Count > 0);
		Checker->Scope.Push(AllocScope(Node->If.Else[0], Checker->Scope.TryPeek()));

		slice<node *> IfElse = SliceFromArray(Node->If.Else); 
		AnalyzeInnerBody(Checker, IfElse);

		const error_info *ErrorInfo = Node->ErrorInfo;
		if (Node->If.Else.Count != 0)
			ErrorInfo = Node->If.Else.Last()->ErrorInfo;
		PopScope(Checker, ErrorInfo);
	}
}

void AnalyzeFor(checker *Checker, node *Node)
{
	scope *ForScope = AllocScope(Node, Checker->Scope.TryPeek());
	scope_guard ForScopeGuard{Checker, ForScope};
	using ft = for_type;
	switch(Node->For.Kind)
	{
		case ft::C:
		{
			if(Node->For.Expr1)
				AnalyzeNode(Checker, Node->For.Expr1);
			if(Node->For.Expr2)
			{
				AnalyzeBooleanExpression(Checker, &Node->For.Expr2);
			}
			if(Node->For.Expr3)
				AnalyzeExpression(Checker, Node->For.Expr3);
		} break;
		case ft::It:
		{
			u32 TypeIdx = AnalyzeExpression(Checker, Node->For.Expr2);
			const type *T = GetType(TypeIdx);
			if(!IsTypeIterable(T))
			{
				RaiseError(false, *Node->For.Expr2->ErrorInfo,
						"Expression is of non iteratable type %s", GetTypeName(T));
				return;
			}
			if(IsUntyped(T))
			{
				TypeIdx = Basic_int;
				T = GetType(TypeIdx);
				FillUntypedStack(Checker, TypeIdx);
			}
			u32 ItType = Basic_error;
			if(T->Kind == TypeKind_Array)
				ItType = T->Array.Type;
			else if(T->Kind == TypeKind_Slice)
				ItType = T->Slice.Type;
			else if(HasBasicFlag(T, BasicFlag_String))
			{
				ItType = Basic_u32;
			}
			else if(HasBasicFlag(T, BasicFlag_Integer))
			{
				ItType = TypeIdx;
			}
			else if(IsTypeMultiReturn(T))
			{
				ItType = T->Struct.Members[0].Type;
			}
			else
				Assert(false);

			if(Node->For.Expr1->Type == AST_ID)
			{
				AddVariable(Checker, Node->For.Expr1->ErrorInfo, ItType,
						Node->For.Expr1->ID.Name, Node->For.Expr1, 0);
			}
			else if(Node->For.Expr1->Type == AST_UNARY)
			{
				auto it = Node->For.Expr1;
				if(IsTypeMultiReturn(T))
				{
					RaiseError(false, *it->ErrorInfo, "Invalid unary operation on function call iterator.");
					return;
				}
				else if(it->Unary.Op == '&' && it->Unary.Operand->Type == AST_ID)
				{
					Node->For.ItByRef = true;
					if(IsString(T))
						ItType = GetPointerTo(Basic_u8);
					else
						ItType = GetPointerTo(ItType);

					AddVariable(Checker, Node->For.Expr1->ErrorInfo, ItType,
							it->Unary.Operand->ID.Name, Node->For.Expr1, 0);
				}
				else
				{
					RaiseError(false, *it->ErrorInfo, "Invalid expression at for in loop. Expected a name for the iterator");
					return;
				}
			}
			else
			{
				Assert(Node->For.Expr1->Type == AST_LIST);
				auto List = Node->For.Expr1->List;
				if(IsTypeMultiReturn(T))
				{
					RaiseError(false, *Node->For.Expr1->ErrorInfo, "Function call iterator should have only 1 name.");
					return;
				}
				if(List.Nodes.Count != 2)
				{
					RaiseError(false, *Node->For.Expr1->ErrorInfo, "Expected exactly 2 names in list in for in iteration. First is the name of the index, second is the name of the iterator");
					if(List.Nodes.Count < 2)
						return;
					List.Nodes.Count = 2;
				}

				const string *Names[2] = {};
				ForArray(Idx, List.Nodes)
				{
					auto it = List.Nodes[Idx];
					if(it->Type != AST_ID)
					{
						bool Error = true;
						if(it->Type == AST_UNARY)
						{
							if(it->Unary.Op == '&' && it->Unary.Operand->Type == AST_ID)
							{
								Node->For.ItByRef = true;
								if(Idx == 0)
								{
									RaiseError(false, *it->ErrorInfo, "Index cannot be iterated by pointer");
								}
								else if(HasBasicFlag(T, BasicFlag_Integer))
								{
									RaiseError(false, *it->ErrorInfo, "Integer cannot be iterated by pointer");
								}
								else
								{
									if(IsString(T))
										ItType = GetPointerTo(Basic_u8);
									else
										ItType = GetPointerTo(ItType);
								}
								Error = false;
								Names[Idx] = it->Unary.Operand->ID.Name;
							}
						}
						if(Error)
						{
							RaiseError(false, *it->ErrorInfo, "Expected a name for the iterator");
							string Tmp = STR_LIT("");
							Names[Idx] = DupeType(Tmp, string);
						}
					}
					else
					{
						Names[Idx] = it->ID.Name;
					}
				}
				if(T->Kind == TypeKind_Array || T->Kind == TypeKind_Slice || HasBasicFlag(T, BasicFlag_String))
				{}
				else
				{
					RaiseError(false, *Node->For.Expr1->ErrorInfo, "Iterating variable of type %s doesn't accept multiple iteration names", GetTypeName(T));
				}
				if(*Names[0] != "")
					AddVariable(Checker, List.Nodes[0]->ErrorInfo, Basic_int, Names[0], List.Nodes[0], 0);
				if(*Names[1] != "")
					AddVariable(Checker, List.Nodes[1]->ErrorInfo, ItType,    Names[1], List.Nodes[1], 0);
			}
			Node->For.ItType = ItType;
			Node->For.ArrayType = TypeIdx;
		} break;
		case ft::While:
		{
			AnalyzeBooleanExpression(Checker, &Node->For.Expr1);
		} break;
		case ft::Infinite:
		{
		} break;
	}

	const error_info *End = NULL;
	if(Node->For.Body.IsValid())
	{
		slice<node *> ForBody = SliceFromArray(Node->For.Body);
		AnalyzeInnerBody(Checker, ForBody);

		const error_info *ErrorInfo = Node->ErrorInfo;
		if (ForBody.Count != 0)
			ErrorInfo = ForBody.Last()->ErrorInfo;
		End = ErrorInfo;
	}
	ForScopeGuard.Release();
	PopScope(Checker, End);
}

u32 FixPotentialFunctionPointer(u32 Type)
{
	const type *Ptr = GetType(Type);
	switch(Ptr->Kind)
	{
		case TypeKind_Function:
		{
			return GetPointerTo(Type);
		} break;
		case TypeKind_Pointer:
		{
			if(Ptr->Pointer.Pointed == INVALID_TYPE)
				return Type;
			u32 NewPointed = FixPotentialFunctionPointer(Ptr->Pointer.Pointed);
			if(NewPointed != Ptr->Pointer.Pointed)
			{
				return GetPointerTo(NewPointed);
			}
			else
			{
				return Type;
			}
		} break;
		case TypeKind_Array:
		{
			u32 NewArrayType = FixPotentialFunctionPointer(Ptr->Array.Type);
			if(NewArrayType != Ptr->Array.Type)
			{
				return GetArrayType(NewArrayType, Ptr->Array.MemberCount);
			}
			else
			{
				return Type;
			}
		} break;
		default: return Type;
	}
}

u32 AnalyzeEnum(checker *Checker, node *Node)
{
	u32 OpaqueType = FindEnumTypeNoModuleRenaming(Node->StructDecl.Name);
	Assert(OpaqueType != Basic_error);
	if(Node->Enum.Items.Count == 0)
	{
		RaiseError(false, *Node->ErrorInfo, "Empty enums are not allowed");
		return Basic_error;
	}

	u32 Type = Basic_error;
	if(Node->Enum.Type)
	{
		Type = GetTypeFromTypeNode(Checker, Node->Enum.Type);
		Assert(Type != Basic_error);
		const type *T = GetType(Type);
		if(!HasBasicFlag(T, BasicFlag_Integer))
		{
			RaiseError(false, *Node->ErrorInfo, "Enum type must be integral, cannot use %s",
					GetTypeName(T));
			return Basic_error;
		}
		
	}
	else
	{
		Type = Basic_int;
	}
	

	dynamic<enum_member> Members = {};
	enum {
		WITH_EXPR,
		NO_EXPR,
	} EnumType = Node->Enum.Items[0]->Item.Expression ? WITH_EXPR : NO_EXPR;

	ForArray(Idx, Node->Enum.Items)
	{
		auto Item = Node->Enum.Items[Idx];
		if(EnumType == WITH_EXPR)
		{
			if(!Item->Item.Expression)
			{
				RaiseError(false, *Item->ErrorInfo, "Missing value. Other members in the enum use values and mixing is not allowed");
			}
		}
		else
		{
			if(Item->Item.Expression)
			{
				RaiseError(false, *Item->ErrorInfo, "Using expression in an enum in which other members don't use expressions is not allowed");

			}
		}
	}

	ForArray(Idx, Node->Enum.Items)
	{
		enum_member Member = {};
		auto Item = Node->Enum.Items[Idx]->Item;
		Member.Name = *Item.Name;
		if(Item.Expression)
		{
			u32 T = AnalyzeExpression(Checker, Item.Expression);
			TypeCheckAndPromote(Checker, Item.Expression->ErrorInfo, Type, T, NULL,
					&Node->Enum.Items.Data[Idx]->Item.Expression, "Enum of type %s cannot contains value of type %s");
			Member.Expr = Item.Expression;
		}
		else
		{
			const_value Value = {};
			Value.Type = const_type::Integer;
			Value.Int.IsSigned = IsSigned(GetType(Type));
			if(Value.Int.IsSigned)
				Value.Int.Signed = Idx;
			else
				Value.Int.Unsigned = Idx;
			Member.Expr = MakeConstant(Node->ErrorInfo, Value);
			Member.Expr->Constant.Type = Type;
		}
		Members.Push(Member);
	}

	FillOpaqueEnum(*Node->Enum.Name, SliceFromArray(Members), Type, OpaqueType, Checker->Imported, Checker->Module);
	return OpaqueType;
}

u32 AnalyzeStructDeclaration(checker *Checker, node *Node)
{
	u32 OpaqueType = FindStructTypeNoModuleRenaming(Node->StructDecl.Name);
	Assert(OpaqueType != Basic_error);
	scope *StructScope = AllocScope(Node, Checker->Scope.TryPeek());
	scope_guard StructScopeGuard{Checker, StructScope};

	u32 SubTypes = INVALID_TYPE;

	type New = {};
	New.Kind = TypeKind_Struct;
	New.Struct.Name = *Node->StructDecl.Name;
	New.Struct.Flags = Node->StructDecl.Flags;

	array<struct_generic_argument> TypeParams(Node->StructDecl.TypeParams.Count);
	ForArray(Idx, Node->StructDecl.TypeParams)
	{
		New.Struct.Flags |= StructFlag_Generic;
		MakeGeneric(StructScope, Node->StructDecl.TypeParams[Idx]);
		TypeParams[Idx] = struct_generic_argument{Node->StructDecl.TypeParams[Idx], INVALID_TYPE, false};
	}
	New.Struct.GenericArguments = SliceFromArray(TypeParams);

	array<struct_member> Members {Node->StructDecl.Members.Count};

	ForArray(Idx, Node->StructDecl.Members)
	{
		node *Member = Node->StructDecl.Members[Idx];
		u32 Type = GetTypeFromTypeNode(Checker, Member->Var.TypeNode);
		//Type = FixPotentialFunctionPointer(Type);
		const type *T = GetType(Type);
		if(T->Kind == TypeKind_Function)
		{
			RaiseError(false, *Member->ErrorInfo, "Cannot put function as struct member, if you want a function pointer declare it as *fn(...)");
			Type = GetPointerTo(Type);
			T = GetType(Type);
		}
		if(Member->Var.Name == NULL)
		{
			if(Idx != 0)
			{
				RaiseError(false, *Member->ErrorInfo, "Subtype declaration needs to come before any struct members, the base type is layed out at the start of the struct");
				ErrorOutType(OpaqueType);
				return Basic_error;
			}
			if(T->Kind != TypeKind_Struct)
			{
				RaiseError(false, *Member->ErrorInfo, "Cannot subtype non struct type %s", GetTypeName(T));
				ErrorOutType(OpaqueType);
				return Basic_error;
			}
			if(T->Struct.SubType != INVALID_TYPE)
			{
				RaiseError(false, *Member->ErrorInfo, "Multi-level subtyping is not allowed");
				ErrorOutType(OpaqueType);
				return Basic_error;
			}
			if(SubTypes != INVALID_TYPE)
			{
				RaiseError(false, *Member->ErrorInfo, "Cannot subtype multiple types! Trying to subtype %s while already subtyping %s", GetTypeName(T), GetTypeName(SubTypes));
				ErrorOutType(OpaqueType);
				return Basic_error;
			}
			if(IsGeneric(SubTypes))
			{
				RaiseError(false, *Member->ErrorInfo, "Cannot subtype a generic");
				ErrorOutType(OpaqueType);
				return Basic_error;
			}

			SubTypes = Type;
			Members.Data[Idx].ID = STR_LIT("base");
			Members.Data[Idx].Type = Type;
			continue;
		}

		Node->StructDecl.Members[Idx]->Var.Type = Type;
		Members.Data[Idx].ID = *Node->StructDecl.Members[Idx]->Var.Name;
		Members.Data[Idx].Type = Type;
	}

	ForArray(Idx, Node->StructDecl.Members)
	{
		if(Node->StructDecl.Members[Idx]->Var.Name == NULL)
			continue;
		for(uint j = Idx + 1; j < Node->StructDecl.Members.Count; ++j)
		{
			if(*Node->StructDecl.Members[Idx]->Var.Name == *Node->StructDecl.Members[j]->Var.Name)
			{
				RaiseError(false, *Node->ErrorInfo, "Invalid struct declaration, members #%d and #%d have the same name `%s`",
						Idx, j, Node->StructDecl.Members[Idx]->Var.Name->Data);
				ErrorOutType(OpaqueType);
				return Basic_error;
			}
		}
	}

	New.Struct.Members = SliceFromArray(Members);
	New.Struct.SubType = SubTypes;
	if(Node->StructDecl.Flags & StructFlag_Union)
	{
		if(Node->StructDecl.Members.Count == 0)
			RaiseError(false, *Node->ErrorInfo, "Empty unions are not allowed");
		if(SubTypes != INVALID_TYPE)
			RaiseError(false, *Node->ErrorInfo, "Unions cannot use subtyping");
	}

	FillOpaqueStruct(OpaqueType, New);
	return OpaqueType;
}

b32 IsNodeEndScope(node *Node)
{
	return Node->Type == AST_SCOPE && Node->ScopeDelimiter.IsUp == false;
}

void CheckBodyForUnreachableCode(slice<node *> Body)
{
	ForArray(Idx, Body)
	{
		node *Node = Body[Idx];
		if(Node->Type == AST_RETURN || Node->Type == AST_YIELD)
		{
			b32 DeadCode = false;
			if(Idx + 1 != Body.Count)
			{
				if(!IsNodeEndScope(Body[Idx+1]) || Idx + 2 != Body.Count)
					DeadCode = true;
			}
			if(DeadCode)
			{
				const char *Name = "return";
				if(Node->Type == AST_YIELD)
					Name = "yield";

				RaiseError(false, *Body[Idx + 1]->ErrorInfo, "Unreachable code after %s statement", Name);
			}
		}
		if(Node->Type == AST_BREAK && Idx + 1 != Body.Count)
		{
			if(!IsNodeEndScope(Body[Idx+1]) || Idx + 2 != Body.Count)
				RaiseError(false, *Body[Idx + 1]->ErrorInfo, "Unreachable code after break statement");
		}
		if(Node->Type == AST_CONTINUE && Idx + 1 != Body.Count)
		{
			if(!IsNodeEndScope(Body[Idx+1]) || Idx + 2 != Body.Count)
				RaiseError(false, *Body[Idx + 1]->ErrorInfo, "Unreachable code after continue statement");
		}
	}
}

void AnalyzeUsing(checker *Checker, node *Node)
{
	Assert(Node->Type == AST_USING);
	node *Expr = Node->TypedExpr.Expr;
	u32 TIdx = AnalyzeExpression(Checker, Expr);
	const type *T = GetType(TIdx);
	if(HasBasicFlag(T, BasicFlag_TypeID))
	{
		TIdx = GetTypeFromTypeNode(Checker, Expr);
		T = GetType(TIdx);
		if(T->Kind != TypeKind_Enum)
		{
			RaiseError(false, *Expr->ErrorInfo, "Invalid type for using expression. `using` is only valid on enum types but this is %s", GetTypeName(T));
			return;
		}
	}
	else if(T->Kind != TypeKind_Struct)
	{
		if(T->Kind == TypeKind_Pointer && T->Pointer.Pointed != INVALID_TYPE && GetType(T->Pointer.Pointed)->Kind == TypeKind_Struct)
		{
			T = GetType(T->Pointer.Pointed);
		}
		else
		{
			RaiseError(false, *Expr->ErrorInfo, "Invalid type on using expression, need an enum, struct, or pointer to struct");
			return;
		}
	}
	Node->TypedExpr.TypeIdx = TIdx;

	switch(Expr->Type)
	{
		case AST_SELECTOR:
		case AST_ID:
		{
			if(T->Kind == TypeKind_Enum)
			{
				For(T->Enum.Members)
				{
					AddVariable(Checker, Node->ErrorInfo, TIdx, DupeType(it->Name, string), Node, 0);
				}
			}
			else
			{
				For(T->Struct.Members)
				{
					AddVariable(Checker, Node->ErrorInfo, it->Type, DupeType(it->ID, string), Node, 0);
					// @Cleanup: Useless DupeType? Maybe taking a pointer from T->Struct.Members is safe
				}
			}
		} break;
		default:
		{
			RaiseError(false, *Expr->ErrorInfo, "Invalid expression for using");
		} break;
	}
}

int CountScopesTilFor(checker *Checker)
{
	scope *Current = Checker->Scope.TryPeek();
	int Scopes = 0;
	while(Current)
	{
		if(Current->ScopeNode->Type == AST_FOR)
		{
			break;
		}
		if (Current->ScopeNode->Type == AST_SCOPE)
			Scopes++;
		Current = Current->Parent;
	}
	return Scopes;
}

void AnalyzeNode(checker *Checker, node *Node)
{
	switch(Node->Type)
	{
		case AST_NOP: {} break;
		case AST_DECL:
		{
			AnalyzeDeclerations(Checker, Node);
		} break;
		case AST_DEFER:
		{
			AnalyzeInnerBody(Checker, Node->Defer.Body);
		} break;
		case AST_IF:
		{
			AnalyzeIf(Checker, Node);
		} break;
		case AST_ASSERT:
		{
			AnalyzeBooleanExpression(Checker, &Node->Assert.Expr);
		} break;
		case AST_USING:
		{
			AnalyzeUsing(Checker, Node);
		} break;
		case AST_CONTINUE:
		{
			b32 FoundContinueScope = false;
			scope *Current = Checker->Scope.TryPeek();
			Node->ContinueBreak.ScopesUp = CountScopesTilFor(Checker);

			while(Current)
			{
				if(Current->ScopeNode->Type == AST_FOR)
				{
					FoundContinueScope = true;
					break;
				}
				Current = Current->Parent;
			}
			if(!FoundContinueScope)
			{
				RaiseError(false, *Node->ErrorInfo, "Invalid context for continue, not a for loop");
			}

		} break;
		case AST_BREAK:
		{
			b32 FoundBreakableScope = false;
			scope *Current = Checker->Scope.TryPeek();
			Node->ContinueBreak.ScopesUp = CountScopesTilFor(Checker);

			b32 MatchError = false;
			while(Current)
			{
				if(Current->ScopeNode->Type == AST_SWITCH)
					MatchError = true;
				else if(Current->ScopeNode->Type == AST_FOR)
				{
					FoundBreakableScope = true;
					break;
				}
				Current = Current->Parent;
			}
			if(!FoundBreakableScope)
			{
				if(MatchError)
				{
					RaiseError(false, *Node->ErrorInfo, "Invalid context for break, not a for loop. To break out of a switch statement use yield instead.");
				}
				else
				{
					RaiseError(false, *Node->ErrorInfo, "Invalid context for break, not a for loop.");
				}
			}
		} break;
		case AST_FOR:
		{
			AnalyzeFor(Checker, Node);
		} break;
		case AST_RETURN:
		{
			u32 FnRetTypeID = ReturnsToType(Checker->CurrentFnReturnTypeIdx);
			if(Node->Return.Expression)
			{
				if(Checker->CurrentFnReturnTypeIdx.Count == 0)
				{
					RaiseError(false, *Node->ErrorInfo, "Trying to return a value in a void function");
					break;
				}
				AnalyzeReturn(Checker, FnRetTypeID, &Node->Return.Expression, Node->ErrorInfo);
			}
			else if(Checker->CurrentFnReturnTypeIdx.Count != 0)
			{
				RaiseError(false, *Node->ErrorInfo, "Function expects a return value, invalid empty return!");
			}
			Node->Return.TypeIdx = FnRetTypeID;
		} break;
		case AST_YIELD:
		{
			u32 T = INVALID_TYPE;
			if(Node->TypedExpr.Expr)
			{
				T = AnalyzeExpression(Checker, Node->TypedExpr.Expr);
				if(IsUntyped(T))
				{
					Checker->UntypedStack.Push(&Node->TypedExpr.TypeIdx);
				}
			}
			Node->TypedExpr.TypeIdx = T;

			b32 FoundYieldScope = false;
			scope *Current = Checker->Scope.TryPeek();

			while(Current)
			{
				if(Current->ScopeNode->Type == AST_SWITCH)
				{
					Current->ScopeNode->Switch.ReturnType = T;
					Current->ScopeNode->Switch.LastYieldNode = &Node->TypedExpr.Expr;
					FoundYieldScope = true;
					break;
				}
				else if(Current->ScopeNode->Type == AST_OR)
				{
					Current->ScopeNode->Or.ResultT = T;
					FoundYieldScope = true;
					break;
				}
				Current = Current->Parent;
			}
			if(!FoundYieldScope)
			{
				RaiseError(false, *Node->ErrorInfo, "yield outside of match statement is not valid");
			}
		} break;
		case AST_SCOPE:
		{
			if(Node->ScopeDelimiter.IsUp)
			{
				Checker->Scope.Push(AllocScope(Node, Checker->Scope.TryPeek()));
			}
			else
			{
				if(!Checker->Scope.TryPeek())
				{
					RaiseError(false, *Node->ErrorInfo, "Unexpected scope closing }");
				}
				PopScope(Checker, Node->ErrorInfo);
			}
		} break;
		case AST_RUN:
		{
			if(Node->Run.Body.Count == 0)
			{
				RaiseError(false, *Node->ErrorInfo, "#run doesn't have an expression");
			}
			else
			{
				string WasBonus = BonusErrorMessage;
				SetBonusMessage(STR_LIT("While evaluating compile time #run. Keep in mind that local variables and function arguments are not available."));

				auto CurrentScope = Checker->Scope;
				auto WasOutOfRun = Checker->OutOfRun;

				Checker->Scope = {};
				Checker->Scope.Push(AllocScope(Node));

				if(Checker->OutOfRun.IsEmpty())
					Checker->OutOfRun = CurrentScope;

				AnalyzeInnerBody(Checker, Node->Run.Body);

				Checker->Scope = CurrentScope;
				Checker->OutOfRun = WasOutOfRun;

				SetBonusMessage(WasBonus);
			}
		} break;
		default:
		{
			AnalyzeExpression(Checker, Node);
		} break;
	}
}

void AnalyzeForModuleStructs(slice<node *>Nodes, module *Module)
{
	for(int I = 0; I < Nodes.Count; ++I)
	{
		if(Nodes[I]->Type == AST_STRUCTDECL)
		{
			node *Node = Nodes[I];
			string Name = *Node->StructDecl.Name;
			type *New = AllocType(TypeKind_Struct);
			New->Struct.Name = Name;
			New->Struct.SubType = INVALID_TYPE;
			New->Struct.Flags |= StructFlag_Opaque;
			For(Node->StructDecl.Members)
			{
				Assert((*it)->Type == AST_VAR);
				if((*it)->Var.Name == NULL)
				{
					// just mark it so that any subtyping struct knows that this is multi-level
					// getting the actual type of the subtype is not safe here since not all structs are added yet
					New->Struct.SubType = Basic_bool;
				}
			}

			array<struct_generic_argument> TypeParams(Node->StructDecl.TypeParams.Count);
			if(TypeParams.Count > 0)
				New->Struct.Flags |= StructFlag_Generic;
			ForArray(Idx, Node->StructDecl.TypeParams)
			{
				TypeParams[Idx] = struct_generic_argument{Node->StructDecl.TypeParams[Idx], INVALID_TYPE, false};
			}
			New->Struct.GenericArguments = SliceFromArray(TypeParams);

			// @TODO: Cleanup
			uint Count = GetTypeCount();
			string SymbolName = StructToModuleName(Name, Module->Name);
			bool Error = false;
			for(int i = 0; i < Count; ++i)
			{
				const type *T = GetType(i);
				if(T->Kind == TypeKind_Struct)
				{
					if(T->Struct.Name == SymbolName)
					{
						RaiseError(false, *Nodes[I]->ErrorInfo, "Redifinition of struct %s", Name.Data);
						Error = true;
						break;
					}
				}
				else if(T->Kind == TypeKind_Enum)
				{
					if(T->Enum.Name == SymbolName)
					{
						RaiseError(false, *Nodes[I]->ErrorInfo, "Redifinition of enum %s as struct", Name.Data);
						Error = true;
						break;
					}
				}
			}

			if(!Error)
				AddTypeWithName(New, Name, false);
		}
	}
}

symbol *CreateFunctionSymbol(checker *Checker, node *Node)
{
	string Name = *Node->Fn.Name;

	symbol *Sym = NewType(symbol);
	Sym->Checker = Checker;
	Sym->Name = Node->Fn.Name;
	Sym->Type = Node->Fn.TypeIdx;
	Sym->Flags = SymbolFlag_Function | SymbolFlag_Const | Node->Fn.Flags;
	Sym->Node = Node;
	if(!Node->Fn.Body.IsValid())
		Sym->Flags |= SymbolFlag_Extern;
	if(Node->Fn.LinkName)
		Sym->LinkName = Node->Fn.LinkName;
	else if(Node->Fn.Flags & SymbolFlag_Foreign)
		Sym->LinkName = Node->Fn.Name;
	else
		Sym->LinkName = StructToModuleNamePtr(Name, Checker->Module->Name);
	return Sym;
}

void IntrinsicCheckFunctionType(node *Call)
{
	Assert(Call->Type == AST_CALL);
	// @TODO: the rest of them
	if(CompareFunctionName(Call->Call.SymName, STR_LIT("len")))
	{
		if(Call->Call.Args.Count != 1)
		{
			RaiseError(false, *Call->ErrorInfo, "len() expected 1 argument, got %d.", Call->Call);
			return;
		}
		const type *T = GetType(Call->Call.Type);
		Assert(T->Kind == TypeKind_Function);
		if(T->Function.Returns.Count != 1)
		{
			RaiseError(false, *Call->ErrorInfo, "len() should return exactly 1 argument, but is defined to return %d.", T->Function.Returns.Count);
			return;
		}
		const type *ArgT = GetType(Call->Call.ArgTypes[0]);
		if(ArgT->Kind != TypeKind_Array && ArgT->Kind != TypeKind_Slice && Call->Call.ArgTypes[0] != Basic_string)
		{
			RaiseError(false, *Call->ErrorInfo, "len() argument needs to be either slice, array, or string. Got %s.", GetTypeName(ArgT));
			return;
		}
		if(T->Function.Returns[0] != Basic_int)
		{
			RaiseError(false, *Call->ErrorInfo, "len() should return int, but is defined to return %s", GetTypeName(T->Function.Returns[0]));
			return;
		}
	}
}

bool CompareFunctionName(string Name, string CompareTo)
{
	string ActualName = Name;
	for(int i = 0; i <  Name.Size; ++i)
	{
		if (Name.Data[i] == '<')
		{
			ActualName = SliceString(Name, 0, i);
			break;
		}
	}
	return ActualName == CompareTo;
}

bool CheckIntrinsic(string Name)
{
	string Intrinsics[] = {
		STR_LIT("atomic_add"),
		STR_LIT("atomic_load"),
		STR_LIT("fence"),
		STR_LIT("compare_exchange"),
		STR_LIT("debug_break"),
		STR_LIT("no_compile_output"),
		STR_LIT("raise_error_"),
		STR_LIT("get_build_args"),
		STR_LIT("len"),
		STR_LIT("va_start"),
		STR_LIT("va_end"),
		STR_LIT("add_build_target"),
		STR_LIT("start_test"),
		STR_LIT("end_test"),
		STR_LIT("check_eq"),
		STR_LIT("assert_eq"),
	};
	size_t Len = ARR_LEN(Intrinsics);
	for(int i = 0; i < Len; ++i)
	{
		if(CompareFunctionName(Name, Intrinsics[i]))
		{
			return true;
		}
	}
	return false;
}

symbol *AnalyzeFunctionDecl(checker *Checker, node *Node)
{
	Assert(Node->Type == AST_FN);
	if(Node->Fn.Flags & SymbolFlag_Intrinsic)
	{
		if(!CheckIntrinsic(*Node->Fn.Name))
		{
			RaiseError(false, *Node->ErrorInfo, "Declaration for an unknown intrinsic: %s", Node->Fn.Name->Data);
		}
	}
	u32 FnType = CreateFunctionType(Checker, Node, true);
	Node->Fn.TypeIdx = FnType;
	if(FnType == Basic_error)
		return nullptr;
	return CreateFunctionSymbol(Checker, Node);
}

void AddGlobalVariable(checker *Checker, const string *Name, const string *LinkName, u32 Flags, node *Node, u32 Type)
{
	symbol *Sym = NewType(symbol);
	Sym->Checker = Checker;
	Sym->Name = Name;
	Sym->LinkName = LinkName;
	Sym->Type = Type;
	Sym->Flags = Flags;
	Sym->Node = Node;

	bool Success = Checker->Module->Globals.Add(*Name, Sym);
	if(!Success)
	{
		symbol *Redifined = Checker->Module->Globals[*Name];
		Assert(Redifined);
		RaiseError(false, *Node->ErrorInfo, "Variable %s redifines other symbol in file %s at (%d:%d)",
				Name->Data,
				Redifined->Node->ErrorInfo->FileName, Redifined->Node->ErrorInfo->Range.StartLine, Redifined->Node->ErrorInfo->Range.StartChar);
	}
}

void AnalyzeGlobalVariables(checker *Checker, slice<node *> Nodes, module *Module)
{
	for(int I = 0; I < Nodes.Count; ++I)
	{
		if(Nodes[I]->Type == AST_DECL)
		{
			node *Node = Nodes[I];
			if(Node->Decl.Flags & SymbolFlag_AlreadyAnalyzed)
				continue;
			u32 Type = AnalyzeDeclerations(Checker, Node, true);
			if(Node->Decl.Expression)
			{
				if(!IsConstant(Checker, Node->Decl.Expression))
				{
					RaiseError(false, *Node->Decl.Expression->ErrorInfo, "Expression for global variable must be constant");
					continue;
				}
			}
			if(Node->Decl.LHS->Type == AST_ID)
			{
				const string *Name = Node->Decl.LHS->ID.Name;
				string PassName = *Name;
				const string *LinkName = NULL;
				if(Node->Decl.LinkName)
					LinkName = Node->Decl.LinkName;
				else
					LinkName = StructToModuleNamePtr(PassName, Module->Name);

				u32 Flags = Node->Decl.Flags & ~SymbolFlag_Function;
				AddGlobalVariable(Checker, Name, LinkName, Flags, Node, Type);
			}
			else if(Node->Decl.LHS->Type == AST_LIST)
			{
				RaiseError(false, *Node->ErrorInfo, "Multi-variable declaration is not allowed in global scope"); 
				continue;

#if 0
				const type *T = GetType(Type);
				if(T->Kind != TypeKind_Struct || (T->Struct.Flags & StructFlag_FnReturn) == 0)
				{
					RaiseError(false, *Node->ErrorInfo,
							"Left-hand side is a declaration list but right-hand does not yield multiple values");
					continue;
				}

				slice<node *> Nodes = Node->Decl.LHS->List.Nodes;
				For(Nodes)
				{
					if((*it)->Type != AST_ID)
					{
						RaiseError(, *(*it)->ErrorInfo,
								"Only identifiers are allowed in the left-hand side list of declaration");
					}
					string Name = *(*it)->ID.Name;
					symbol *Sym = NewType(symbol);
					Sym->Checker = Checker;
					Sym->Name = (*it)->ID.Name;
					Sym->LinkName = StructToModuleNamePtr(Name, Module->Name);
					Sym->Type = Type;
					Sym->Flags = Node->Decl.Flags;
					Sym->Node = Node;
					bool Success = Checker->Module->Globals.Add(Name, Sym);
					if(!Success)
					{
						symbol *Redifined = Checker->Module->Globals[Name];
						Assert(Redifined);
						RaiseError(, *Nodes[I]->ErrorInfo, "Variable %s redifines other symbol in file %s at (%d:%d)",
								Name.Data,
								Redifined->Node->ErrorInfo->FileName, Redifined->Node->ErrorInfo->Range.StartLine, Redifined->Node->ErrorInfo->Range.StartChar);
					}

				}

#endif
			}
			else
			{
				// @NOTE: I don't think there is any way to get here
				RaiseError(false, *Node->ErrorInfo, "Invalid left-hand side of declaration");
			}
		}
	}
}

bool IsSimpleGlobalExpression(node *Node, dynamic<const string*> &KnownNames)
{
	if(!Node)
		return true;

	switch(Node->Type)
	{
		case AST_ID:
		{
			for(const string *Known : KnownNames)
				if(*Node->ID.Name == *Known)
					return true;
			return false;
		} break;
		case AST_CHARLIT:
		return true;
		case AST_CONSTANT:
		return true;
		case AST_BINARY:
		return IsSimpleGlobalExpression(Node->Binary.Left, KnownNames) && IsSimpleGlobalExpression(Node->Binary.Right, KnownNames);
		case AST_UNARY:
		return IsSimpleGlobalExpression(Node->Unary.Operand, KnownNames);
		default:
		break;
	}
	return false;
}

void AnalyzeSimpleGlobalVariables(checker *Checker, slice<node *> Nodes)
{
	dynamic<const string *> KnownNames = {};
	for(auto *Node : Nodes)
	{
		if(Node->Type == AST_DECL)
		{
			if((Node->Decl.Flags & SymbolFlag_Const) == 0)
				continue;
			if(Node->Decl.LHS->Type != AST_ID)
				continue;
			if(Node->Decl.Type)
			{
				u32 T = GetTypeFromTypeNode(Checker, Node->Decl.Type, 0);
				if(T == Basic_error)
					continue;
			}
			if(!IsSimpleGlobalExpression(Node->Decl.Expression, KnownNames))
				continue;

			u32 Type = AnalyzeDeclerations(Checker, Node, true);
			const string *Name = Node->Decl.LHS->ID.Name;
			string PassName = *Name;
			const string *LinkName = NULL;
			if(Node->Decl.LinkName)
				LinkName = Node->Decl.LinkName;
			else
				LinkName = StructToModuleNamePtr(PassName, Checker->Module->Name);

			Node->Decl.Flags |= SymbolFlag_AlreadyAnalyzed;
			u32 Flags = Node->Decl.Flags & ~SymbolFlag_Function;
			AddGlobalVariable(Checker, Name, LinkName, Flags, Node, Type);
			KnownNames.Push(Name);
		}
	}
	KnownNames.Free();
}

void FindAndReplaceGlobalLambdasWithFunctions(slice<node *> Nodes)
{
	ForArray(Idx, Nodes)
	{
		node *Node = Nodes[Idx];
		if(Node->Type == AST_DECL)
		{
			if(!Node->Decl.Expression || Node->Decl.Expression->Type != AST_LAMBDA)
				continue;

			if(!Node->Decl.Type)
			{
				RaiseError(false, *Node->ErrorInfo, "Global lambda declaration must be given a type.");
				continue;
			}
			if(Node->Decl.Type->Type != AST_FN)
			{
				RaiseError(false, *Node->ErrorInfo, "Invalid type declared for global lambda, not a function type.");
				continue;
			}
			if(Node->Decl.LHS->Type != AST_ID)
			{
				RaiseError(false, *Node->ErrorInfo, "Invalid left-hand side for lambda declaration, expected a single name.");
				continue;
			}
			if((Node->Decl.Flags & SymbolFlag_Const) == 0)
				continue;

			node *T = Node->Decl.Type;
			node *Lambda = Node->Decl.Expression;
			auto ArgsRes = CheckAndGetLambdaArgs(Lambda, T->Fn.Args.Count);
			if(ArgsRes == std::nullopt)
				continue;

			slice<node*> Args = ArgsRes.value();
			for(int i = 0; i < Args.Count; ++i)
			{
				T->Fn.Args[i]->Var.Name = Args[i]->ID.Name;
			}

			T->Fn.Body = {};
			if(Lambda->Lambda.SingleExpr)
			{
				T->Fn.Body.Push(MakeScope(Lambda->Lambda.SingleExpr->ErrorInfo, true));
				T->Fn.Body.Push(MakeReturn(Lambda->Lambda.SingleExpr->ErrorInfo, Lambda->Lambda.SingleExpr));
				T->Fn.Body.Push(MakeScope(Lambda->Lambda.SingleExpr->ErrorInfo, false));
			}
			else
			{
				dynamic<node *> Body = {};
				for(node *n : Lambda->Lambda.Body)
					Body.Push(n);
				T->Fn.Body = Body;
			}
			T->Fn.Name = Node->Decl.LHS->ID.Name;
			if(Node->Decl.Flags & SymbolFlag_Public)
				T->Fn.Flags |= SymbolFlag_Public;
			Nodes.Data[Idx] = T;
		}
	}
}

void AnalyzeFunctionDecls(checker *Checker, dynamic<node *> *NodesPtr, module *Module)
{
	Checker->Nodes = NodesPtr;
	Checker->Module = Module;
	Checker->Scope = {};
	Checker->CurrentFnReturnTypeIdx = {};
	//Checker->Scope.Push(AllocScope(NULL));

	slice<node *> Nodes = SliceFromArray(*NodesPtr);

	for(int I = 0; I < Nodes.Count; ++I)
	{
		if(Nodes[I]->Type == AST_FN)
		{
			node *Node = Nodes[I];
			symbol *Sym = AnalyzeFunctionDecl(Checker, Node);
			if(!Sym) {
				Node->Fn.AlreadyAnalyzed = true;
				continue;
			}
			bool Success = Checker->Module->Globals.Add(*Node->Fn.Name, Sym);
			if(!Success)
			{
				symbol *Redifined = Checker->Module->Globals[*Node->Fn.Name];
				Assert(Redifined);
				RaiseError(false, *Nodes[I]->ErrorInfo, "Function %s redifines other symbol in file %s at (%d:%d)",
						Node->Fn.Name->Data,
						Redifined->Node->ErrorInfo->FileName, Redifined->Node->ErrorInfo->Range.StartLine, Redifined->Node->ErrorInfo->Range.StartChar);
			}
		}
	}
}

void AnalyzeEnumDefinitions(checker *Checker, slice<node *> Nodes, module *)
{
	for(int I = 0; I < Nodes.Count; ++I)
	{
		if(Nodes[I]->Type == AST_ENUM)
		{
			string Name = *Nodes[I]->Enum.Name;
			type *New = AllocType(TypeKind_Enum);
			New->Enum.Name = Name;
			u32 Type = Basic_error;
			if(Nodes[I]->Enum.Type)
			{
				Type = GetTypeFromTypeNode(Checker, Nodes[I]->Enum.Type);
				if(Type == Basic_error)
					continue;

				const type *T = GetType(Type);
				if(!HasBasicFlag(T, BasicFlag_Integer))
				{
					RaiseError(false, *Nodes[I]->ErrorInfo, "Enum type must be integral, cannot use %s",
							GetTypeName(T));
				}

			}
			else
			{
				Type = Basic_int;
			}
			New->Enum.Type = Type;

			// @TODO: Cleanup
			uint Count = GetTypeCount();
			string SymbolName = Name;
			bool Error = false;
			for(int i = 0; i < Count; ++i)
			{
				const type *T = GetType(i);
				if(T->Kind == TypeKind_Struct)
				{
					if(T->Struct.Name == SymbolName)
					{
						RaiseError(false, *Nodes[I]->ErrorInfo, "Redifinition of struct %s", Name.Data);
						Error = true;
						break;
					}
				}
				else if(T->Kind == TypeKind_Enum)
				{
					if(T->Enum.Name == SymbolName)
					{
						RaiseError(false, *Nodes[I]->ErrorInfo, "Redifinition of enum %s as struct", Name.Data);
						Error = true;
						break;
					}
				}
			}

			if(!Error)
				AddType(New);
		}
	}
}

void AnalyzeForUserDefinedTypes(checker *Checker, slice<node *> Nodes, bool ReportErrors)
{
	for(int I = 0; I < Nodes.Count; ++I)
	{
		if(Nodes[I]->Type == AST_DECL)
		{
			node *Node = Nodes[I];
			u32 GetTypeFlags = 0;
			if(Node->Decl.Type && Node->Decl.Type->Type == AST_ID)
			{
				u32 T = GetTypeFromTypeNode(Checker, Node->Decl.Type, 0);
				if(T != Basic_type)
					continue;

				GetTypeFlags = ReportErrors ? GetType_Error : 0;
			}

			if(Node->Decl.LHS->Type != AST_ID)
				continue;

			u32 T = GetTypeFromTypeNode(Checker, Node->Decl.Expression, GetTypeFlags);
			if(T == Basic_error)
				continue;

			string Name = *Node->Decl.LHS->ID.Name;
			string *TypeName = StructToModuleNamePtr(Name, Checker->Module->Name);

			AddNameToTypeMap(TypeName, T);
			Nodes[I]->Type = AST_NOP;
		}
	}
}

void AnalyzeEnums(checker *Checker, slice<node *>Nodes)
{
	for(int I = 0; I < Nodes.Count; ++I)
	{
		if(Nodes[I]->Type == AST_ENUM)
		{
			u32 T = AnalyzeEnum(Checker, Nodes[I]);
			if(T != Basic_error && DumpingInfo)
			{
				TypeNodeRecord.insert({T, Nodes[I]});
			}
		}
	}
}

u32 MakeCVAList(node *Node)
{
	u32 OpaqueType = FindStructTypeNoModuleRenaming(Node->StructDecl.Name);

	// Stolen from Odin
	dynamic<struct_member> Fields = {};
	u32 VoidP = GetPointerTo(INVALID_TYPE);
	switch (g_TargetArch) {
		case Arch_x86_64:
		switch (PTarget)
		{
			case platform_target::VOS:
			case platform_target::UnixBased:
			Fields.Push({STR_LIT("gp_offset"), Basic_u32});
			Fields.Push({STR_LIT("fp_offset"), Basic_u32});
			Fields.Push({STR_LIT("overflow_arg_area"), VoidP});
			Fields.Push({STR_LIT("reg_save_area"), VoidP});
			default:
			break;
		}
		break;

		case Arch_arm64:
		switch (PTarget)
		{
			case platform_target::VOS:
			case platform_target::UnixBased:
			Fields.Push({STR_LIT("__stack"), VoidP});
			Fields.Push({STR_LIT("__gr_top"), VoidP});
			Fields.Push({STR_LIT("__vr_top"), VoidP});
			Fields.Push({STR_LIT("__gr_offs"), Basic_i32});
			Fields.Push({STR_LIT("__vr_offs"), Basic_i32});
			default:
			break;
		}
		break;
		default: break;
	}
	if (Fields.Count == 0)
	{
		Fields.Push({STR_LIT("p"), VoidP});
	}
	type T = {};
	T.Kind = TypeKind_Struct;
	T.Struct.Name = *Node->StructDecl.Name;
	T.Struct.Flags = Node->StructDecl.Flags;
	T.Struct.Members = SliceFromArray(Fields);

	FillOpaqueStruct(OpaqueType, T);
	return OpaqueType;
}

void AnalyzeDefineStructs(checker *Checker, slice<node *>Nodes)
{
	AddingOpaqueStructs = true;
	for(int I = 0; I < Nodes.Count; ++I)
	{
		if(Nodes[I]->Type == AST_STRUCTDECL)
		{
			u32 T = 0;
			if(Nodes[I]->StructDecl.Name && *Nodes[I]->StructDecl.Name == STR_LIT("base.va_list"))
			{
				T = MakeCVAList(Nodes[I]);
			}
			else
			{
				T = AnalyzeStructDeclaration(Checker, Nodes[I]);
			}
			Nodes[I]->StructDecl.IsError = T == Basic_error;
			if(T != Basic_error && DumpingInfo)
			{
				TypeNodeRecord.insert({T, Nodes[I]});
			}
		}
	}
	AddingOpaqueStructs = false;
}

void AnalyzeFillStructCaches(checker *Checker, slice<node *> Nodes)
{
	UNUSED(Checker);
	for(int I = 0; I < Nodes.Count; ++I)
	{
		if(Nodes[I]->Type == AST_STRUCTDECL)
		{
			node *Node = Nodes[I];
			if(Node->StructDecl.IsError)
				continue;
			
			u32 TypeIdx = FindStructTypeNoModuleRenaming(Node->StructDecl.Name);
			if((GetType(TypeIdx)->Struct.Flags & StructFlag_Generic) == 0)
			{
				SetStructCache(TypeIdx);
			}
		}
	}

}

void CheckForRecursiveStructs(checker *Checker, slice<node *> Nodes)
{
	UNUSED(Checker);
	for(int I = 0; I < Nodes.Count; ++I)
	{
		if(Nodes[I]->Type == AST_STRUCTDECL)
		{
			node *Node = Nodes[I];
			if(Node->StructDecl.IsError)
				continue;

			u32 TypeIdx = FindStructTypeNoModuleRenaming(Node->StructDecl.Name);
			if((GetType(TypeIdx)->Struct.Flags & StructFlag_Generic) == 0)
			{
				int Failed = -1;
				if(!VerifyNoStructRecursion(TypeIdx, &Failed))
				{
					node *Member = Node->StructDecl.Members[Failed];
					string Name = GetTypeNameAsString(TypeIdx);
					RaiseError(false, *Member->ErrorInfo, "Member %s of struct %s recursively uses the struct's type, you can try to replace it with a pointer %s: *%s",
							Member->Var.Name->Data, Name.Data, Member->Var.Name->Data, GetTypeName(Member->Var.Type));
				}
			}
		}
	}

}

string MakeNonGenericName(string GenericName)
{
	b32 IsNameGeneric = false;
	for(int i = 0; i < GenericName.Size; ++i)
	{
		if(GenericName.Data[i] == '<')
		{
			IsNameGeneric = true;
			break;
		}
	}
	if(!IsNameGeneric)
		return GenericName;

	string_builder Builder = MakeBuilder();
	for(int i = 0; i < GenericName.Size; ++i)
	{
		if(GenericName.Data[i] == '<')
		{
			i++;
			int Depth = 1;
			while (i < GenericName.Size && Depth > 0)
			{
				if(GenericName.Data[i] == '<')
					Depth++;
				if(GenericName.Data[i] == '>')
					Depth--;
				i++;
			}

			if(i >= GenericName.Size)
				break;
		}

		Builder += GenericName.Data[i];
	}

	return MakeString(Builder);
}

b32 IsFunctionCorrectProfileCallback(const type *T)
{
	if(T->Kind == TypeKind_Pointer)
	{
		if(T->Pointer.Pointed == INVALID_TYPE)
			return false;
		T = GetType(T->Pointer.Pointed);
	}
	if(T->Kind != TypeKind_Function)
		return false;

	if(T->Function.ArgCount != 2
			|| !IsString(GetType(T->Function.Args[0]))
			|| T->Function.Args[1] != Basic_u64)
		return false;

	if(T->Function.Returns.Count != 0)
		return false;

	return true;
}

void Analyze(checker *Checker, dynamic<node *> &Nodes)
{
	for(int I = 0; I < Nodes.Count; ++I)
	{
		node *Node = Nodes[I];
		if(Node->Type == AST_FN)
		{
			if(Node->Fn.TypeIdx == Basic_error)
				continue;
			if((Node->Fn.Flags & SymbolFlag_Intrinsic) == 0 && (Node->Fn.Flags & SymbolFlag_Generic) == 0)
			{
				if(Node->Fn.ProfileCallback)
				{
					u32 TIdx = AnalyzeExpression(Checker, Node->Fn.ProfileCallback);
					Node->Fn.CallbackType = TIdx;
					const type *T = GetType(TIdx);
					if(!IsFunctionCorrectProfileCallback(T))
					{
						RaiseError(false, *Node->ErrorInfo, 
								"@profile callback is of incorrect type %s\n"
								"Expected fn(fn_name: string, cycles_taken: int);",
								GetTypeName(T));
					}
				}

				AnalyzeFunctionBody(Checker, Node->Fn.Body, Node, Node->Fn.TypeIdx);
			}
		}
		else if(Node->Type == AST_RUN)
		{
			if(Node->Run.Body.Count == 0)
			{
				RaiseError(false, *Node->ErrorInfo, "#run doesn't have an expression");
			}
			AnalyzeInnerBody(Checker, Node->Run.Body);
		}
	}
}

