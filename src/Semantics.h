#pragma once
#include "Basic.h"
#include "Dict.h"
#include "Module.h"
#include "Parser.h"
#include "Type.h"
#include "Stack.h"

enum SymbolFlag
{
	SymbolFlag_None = 0,
	SymbolFlag_Public      = BIT(0),
	SymbolFlag_Const       = BIT(1),
	SymbolFlag_Shadow      = BIT(2),
	SymbolFlag_Function    = BIT(3),
	SymbolFlag_Foreign     = BIT(4),
	SymbolFlag_VarFunc     = BIT(5),
	SymbolFlag_Generic     = BIT(6),
	SymbolFlag_Intrinsic   = BIT(7),
	SymbolFlag_Extern      = BIT(8),
	SymbolFlag_Inline      = BIT(9),
	SymbolFlag_LocalStatic = BIT(10),
	SymbolFlag_NoReturn    = BIT(11),
	SymbolFlag_AlreadyAnalyzed = BIT(12),
	SymbolFlag_NoCheck     = BIT(13),
	SymbolFlag_Self        = BIT(14),
	SymbolFlag_ThreadLocal = BIT(15),
};

struct generic_generated
{
	u32 T;
	symbol *S;
};

struct symbol
{
	const string *Name;
	const string *LinkName;
	node *Node;
	checker *Checker; // @NULLABLE
	dynamic<generic_generated> Generated;
	u32 Type;
	u32 Flags;
	u32 Register;
};

struct scope
{
	node *ScopeNode;
	scope *Parent;
	dict<symbol> Symbols;
};

struct checker
{
	stack<scope *> Scope;
	stack<scope *> OutOfRun;
	module *Module;
	slice<import> Imported;
	stack<u32 *> UntypedStack;
	stack<u32> AutoEnum;
	dynamic<node *> *Nodes;
	slice<u32> CurrentFnReturnTypeIdx;
	string File;
};

enum get_type_from_node_flags: u32
{
	GetType_NoFlag = 0x0,
	GetType_Error  = 0x1,
	GetType_AllowUnresolvedGenericStruct = 0x2,
};

void AddFunctionToModule(checker *Checker, node *FnNode);
node *FindFunction(checker *Checker, string *Name);
void AnalyzeNode(checker *Checker, node *Node);
void AddVariable(checker *Checker, const error_info *ErrorInfo, u32 Type, const string *ID, node *Node, u32 Flags);
u32 AnalyzeExpression(checker *Checker, node *Expr);
symbol *AnalyzeFunctionDecl(checker *Checker, node *Node);
typedef struct {
	u32 From;
	u32 To;
	const type *FromT;
	const type *ToT;
} promotion_description;

promotion_description PromoteType(const type *Promotion, const type *Left, const type *Right, u32 LeftIdx, u32 RightIdx);
u32 TypeCheckAndPromote(checker *Checker, const error_info *ErrorInfo, u32 Left, u32 Right, node **LeftNode, node **RightNode, const char *ErrorFmt);
scope *AllocScope(node *Node, scope *Parent = NULL);
b32 ScopesMatch(scope *A, scope *B);
void CheckBodyForUnreachableCode(slice<node *> Body);
b32 IsScopeInOrEq(scope *SearchingFor, scope *S);
string MakeNonGenericName(string GenericName);
void AnalyzeInnerBody(checker *Checker, slice<node *> Body);
u32 AnalyzeBooleanExpression(checker *Checker, node **NodePtr);
u32 AnalyzeStructDeclaration(checker *Checker, node *Node);
bool CheckIntrinsic(string Name);
symbol *FindSymbolFromNode(checker *Checker, node *Node, module **OutModule = NULL);
u32 GetTypeFromTypeNode(checker *Checker, node *TypeNode, u32 Flags = GetType_Error, b32 *OutIsAutoDefineGeneric=NULL);
void FillUntypedStack(checker *Checker, u32 Type);
void AnalyzeFunctionBody(checker *Checker, dynamic<node *> &Body, node *FnNode, u32 FunctionTypeIdx, node *ScopeNode = NULL);
symbol *CreateFunctionSymbol(checker *Checker, node *Node);
void AnalyzeForModuleStructs(slice<node *>Nodes, module *Module);
void AnalyzeEnumDefinitions(checker *Checker, slice<node *> Nodes, module *Module);
void AnalyzeForUserDefinedTypes(checker *Checker, slice<node *> Nodes, bool ReportErrors);
void AnalyzeDefineStructs(checker *Checker, slice<node *> Nodes);
void CheckForRecursiveStructs(checker *Checker, slice<node *> Nodes);
void AnalyzeEnums(checker *Checker, slice<node *> Nodes);
void AnalyzeGlobalVariables(checker *Checker, slice<node *> Nodes, module *ThisModule);
void AnalyzeFillStructCaches(checker *Checker, slice<node *> Nodes);
void AnalyzeFunctionDecls(checker *Checker, dynamic<node *> *NodesPtr, module *ThisModule);
u32 CreateFunctionType(checker *Checker, node *FnNode, bool Error=false, b32 *OutAutoDef=NULL);
u32 FindType(checker *Checker, const string *Name, const string *ModuleNameOptional=NULL);
const symbol *FindSymbol(checker *Checker, const string *ID);
u32 GetVariable(checker *Checker, const string *ID, bool *Found);
void FindAndReplaceGlobalLambdasWithFunctions(slice<node *> Nodes);
void AnalyzeSimpleGlobalVariables(checker *Checker, slice<node *> Nodes);
bool CompareFunctionName(string Name, string CompareTo);
void IntrinsicCheckFunctionType(node *Call);
node *TryResolveSelfFunction(u32 OperandT, string Selected);

void Analyze(checker *Checker, dynamic<node *> &Nodes);

