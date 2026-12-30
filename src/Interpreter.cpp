#include "ConstVal.h"
#include "Dynamic.h"
#include "DynamicLib.h"
#include "Errors.h"
#include "IR.h"
#include "InterpDebugger.h"
#include "Memory.h"
#include "Pipeline.h"
#include "Platform.h"
#include "VString.h"
#include "vlib.h"
#include "Semantics.h"
#include <Interpreter.h>
#include <Type.h>
#include <Log.h>
#include <cstddef>
#include <emmintrin.h>
#include <immintrin.h>
#include <x64CodeWriter.h>
#include <math.h>
#include <xmmintrin.h>
#include <smmintrin.h>
#include "InterpBinaryOps.h"
#include "InterpCasts.h"

bool g_DontErrorForMissingGlobals = false;
bool g_InterpreterTrace = false;
bool g_StopCompileOutput = false;
dynamic<DLIB> g_DLs = {};
dynamic<std::tuple<string, compile_info>> g_CompileTargets = {};

#define MARK_BIT 62

void *TagFnPointer(void *Ptr)
{
	return (void *)((u64)Ptr | (1ull << MARK_BIT));
}

void *UntagFnPointer(void *Ptr)
{
	return (void *)((u64)Ptr & ~(1ull << MARK_BIT));
}

b32 IsPointerTagged(void *Ptr)
{
	return ((u64)Ptr & (1ull << MARK_BIT)) != 0;
}

void *InterpreterAllocateString(interpreter *VM, const string *String)
{
	void *Memory = ArenaAllocate(&VM->Arena, String->Size + 1, true);
	memcpy(Memory, String->Data, String->Size);
	((u8 *)Memory)[String->Size] = 0;
	return Memory;
}

template<typename int_t>
void IntForT(const type *T, int_t Value, value *V)
{
	if(T->Kind == TypeKind_Enum)
		T = GetType(T->Enum.Type);

	if(HasBasicFlag(T, BasicFlag_TypeID))
	{
		V->i64 = (size_t)Value;
		return;
	}
	else if(HasBasicFlag(T, BasicFlag_Boolean))
	{
		V->u64 = (u8)Value;
		return;
	}

	Assert(HasBasicFlag(T, BasicFlag_Integer));
	switch(T->Basic.Kind)
	{
		case Basic_u8:
		V->u8 = (u8)Value;
		case Basic_u16:
		V->u16 = (u16)Value;
		case Basic_u32:
		V->u32 = (u32)Value;
		case Basic_u64:
		V->u64 = (u64)Value;
		case Basic_i8:
		V->i8 = (i8)Value;
		case Basic_i16:
		V->i16 = (i16)Value;
		case Basic_i32:
		V->i32 = (i32)Value;
		case Basic_i64:
		V->i64 = (i64)Value;
		case Basic_uint:
		{
			V->u64 = (size_t)Value;
		} break;
		case Basic_int:
		{
			V->i64 = (ssize_t)Value;
		} break;
		default: unreachable;
	}
}

void CopyRegisters(interpreter *VM, interpreter_scope NewScope)
{
	memcpy(NewScope.Registers, VM->Registers.Registers, VM->Registers.LastRegister * sizeof(value));
	NewScope.LastAdded = VM->Registers.LastAdded;
	NewScope.LastRegister = VM->Registers.LastRegister;
}

void InterpSegFault(void *VMPtr)
{
	interpreter *VM = (interpreter *)VMPtr;
	auto b = MakeBuilder();
	b += "Segmantation Fault in interpreter.";
	if(!VM->ErrorInfo.IsEmpty())
	{
		auto err_i = VM->ErrorInfo.Peek();
		b.printf("\nLast known location: %s(%d:%d)", err_i->FileName, err_i->Range.StartLine, err_i->Range.StartChar);
	}
	if(!VM->FunctionStack.IsEmpty())
	{
		b += " Function Stack:\n";
		for(int i = VM->FunctionStack.Data.Count-1; i >= 0; --i)
		{
			string Name = *VM->FunctionStack.Data[i]->Name;
			b.printf("\t%.*s\n", (int)Name.Size, Name.Data);
		}
	}
	else b += '\n';


	string msg = MakeString(b);
	LogCompilerError("%.*s", msg.Size, msg.Data);

	slice<basic_block> Blocks = {};
	if(!VM->FunctionStack.IsEmpty())
		Blocks = SliceFromArray(VM->FunctionStack.Peek()->Blocks);
	DoDebugPrompt(VM, VM->Executing->Code, Blocks, VM->AtInstructionIndex);

	printf("Exiting...\n");
	exit(1);
}

#include <dyncall.h>
#include <dyncall_callback.h>

char GetSigChar(const type *T, int *NumberOfElems, DCaggr **ExtraArg, dynamic<DCaggr*> AggrToFree)
{
	char Sig = 0;
	switch(T->Kind)
	{
		case TypeKind_Basic:
		{
			switch (T->Basic.Kind)
			{
				case Basic_bool:
				{
					Sig = DC_SIGCHAR_BOOL;
				} break;
				case Basic_u8:
				{
					Sig = DC_SIGCHAR_UCHAR;
				} break;
				case Basic_u16:
				{
					Sig = DC_SIGCHAR_USHORT;
				} break;
				case Basic_u32:
				{
					Sig = DC_SIGCHAR_UINT;
				} break;
				case Basic_u64:
				{
					Sig = DC_SIGCHAR_ULONGLONG;
				} break;
				case Basic_i8:
				{
					Sig = DC_SIGCHAR_CHAR;
				} break;
				case Basic_i16:
				{
					Sig = DC_SIGCHAR_SHORT;
				} break;
				case Basic_i32:
				{
					Sig = DC_SIGCHAR_INT;
				} break;
				case Basic_i64:
				{
					Sig = DC_SIGCHAR_LONGLONG;
				} break;
				case Basic_f32:
				{
					Sig = DC_SIGCHAR_FLOAT;
				} break;
				case Basic_f64:
				{
					Sig = DC_SIGCHAR_DOUBLE;
				} break;
				case Basic_type:
				case Basic_int:
				{
					int RegisterSize = GetRegisterTypeSize() / 8;
					switch(RegisterSize)
					{
						case 8: Sig = DC_SIGCHAR_LONGLONG; break;
						case 4: Sig = DC_SIGCHAR_INT; break;
						case 2: Sig = DC_SIGCHAR_SHORT; break;
						default: unreachable;
					}
				} break;
				case Basic_uint:
				{
					int RegisterSize = GetRegisterTypeSize() / 8;
					switch(RegisterSize)
					{
						case 8: Sig = DC_SIGCHAR_ULONGLONG; break;
						case 4: Sig = DC_SIGCHAR_UINT; break;
						case 2: Sig = DC_SIGCHAR_USHORT; break;
						default: unreachable;
					}
				} break;
				case Basic_string:
				{
					Sig = DC_SIGCHAR_AGGREGATE;
					*ExtraArg = MakeAggr(Basic_string, AggrToFree);
				} break;
				case Basic_UntypedFloat:
				case Basic_UntypedInteger:
				case Basic_auto:
				case Basic_module:
				case Basic_error:
				Assert(false);
			}
		} break;
		case TypeKind_Array:
		{
			if(NumberOfElems)
			{
				*NumberOfElems = T->Array.MemberCount;
				Sig = GetSigChar(GetType(T->Array.Type), NULL, ExtraArg, AggrToFree);
			}
			else
			{
				Sig = DC_SIGCHAR_POINTER;
			}
		} break;
		case TypeKind_Pointer:
		{
			Sig = DC_SIGCHAR_POINTER;
		} break;
		case TypeKind_Enum:
		{
			Sig = GetSigChar(GetType(T->Enum.Type), NumberOfElems, ExtraArg, AggrToFree);
		} break;
		case TypeKind_Slice:
		{
			*ExtraArg = MakeAggr(T, AggrToFree);
			Sig = DC_SIGCHAR_AGGREGATE;
		} break;
		case TypeKind_Struct:
		{
			*ExtraArg = MakeAggr(T, AggrToFree);
			Sig = DC_SIGCHAR_AGGREGATE;
		} break;
		default: unreachable;
	}
	return Sig;
}

interpret_result PerformNativeFunctionCall(interpreter *VM, void *Ptr, u32 StoreResult, slice<value> Args)
{
	function *F = (function *)((u64)Ptr & ~(1ull << MARK_BIT));

	code_chunk *Executing = VM->Executing;
	interpreter_scope CurrentScope = VM->Registers;
	interpreter_scope NewScope = {};


	VM->Registers = NewScope;

	interpret_result Result = InterpretFunction(VM, *F, Args);

	VM->Registers = CurrentScope;
	VM->Executing = Executing;

	if(StoreResult != -1)
		VM->Registers.AddValue(StoreResult, Result.Result);

	return Result;
}

struct call_back_data
{
	interpreter *VM;
	void *FnTagged;
};

DCsigchar DynCallbackHandler(DCCallback *_, DCArgs *args, DCValue *result, void *userdata)
{
	auto data = (call_back_data*)userdata;
	Assert(IsPointerTagged(data->FnTagged));
	function *F = (function *)((u64)data->FnTagged & ~(1ull << MARK_BIT));
	const type *FnT = GetType(F->Type);
	Assert(FnT->Kind == TypeKind_Function);
	array<value> Args = {(size_t)FnT->Function.ArgCount};
	for(int ArgI = 0; ArgI < FnT->Function.ArgCount; ++ArgI)
	{
		const type *T = GetType(FnT->Function.Args[ArgI]);
		value v = {};
		v.Type = FnT->Function.Args[ArgI];
		switch(T->Kind)
		{
			case TypeKind_Basic:
			{
				switch (T->Basic.Kind)
				{
					case Basic_bool:
					{
						v.u8 = dcbArgBool(args);
					} break;
					case Basic_u8:
					{
						v.u8 = dcbArgUChar(args);
					} break;
					case Basic_u16:
					{
						v.u16 = dcbArgUShort(args);
					} break;
					case Basic_u32:
					{
						v.u32 = dcbArgUInt(args);
					} break;
					case Basic_u64:
					{
						v.u64 = dcbArgULongLong(args);
					} break;
					case Basic_i8:
					{
						v.i8 = dcbArgChar(args);
					} break;
					case Basic_i16:
					{
						v.i16 = dcbArgShort(args);
					} break;
					case Basic_i32:
					{
						v.i32 = dcbArgInt(args);
					} break;
					case Basic_i64:
					{
						v.i64 = dcbArgLongLong(args);
					} break;
					case Basic_f32:
					{
						v.f32 = dcbArgFloat(args);
					} break;
					case Basic_f64:
					{
						v.f64 = dcbArgDouble(args);
					} break;
					case Basic_type:
					case Basic_int:
					{
						int RegisterSize = GetRegisterTypeSize() / 8;
						switch(RegisterSize)
						{
							case 8: v.i64 = dcbArgLongLong(args); break;
							case 4: v.i32 = dcbArgInt(args); break;
							case 2: v.i16 = dcbArgShort(args); break;
							default: unreachable;
						}
					} break;
					case Basic_uint:
					{
						int RegisterSize = GetRegisterTypeSize() / 8;
						switch(RegisterSize)
						{
							case 8: v.u64 = dcbArgULongLong(args); break;
							case 4: v.u32 = dcbArgUInt(args); break;
							case 2: v.u16 = dcbArgUShort(args); break;
							default: unreachable;
						}
					} break;
					case Basic_string:
					case Basic_UntypedFloat:
					case Basic_UntypedInteger:
					case Basic_auto:
					case Basic_module:
					case Basic_error:
					Assert(false);
				}
			} break;
			case TypeKind_Pointer:
			{
				v.ptr = dcbArgPointer(args);
			} break;
			case TypeKind_Array:
			case TypeKind_Slice:
			case TypeKind_Struct:
			default:
			{
				LDEBUG("%s", GetTypeName(T));
				unreachable;
			}
		}
	}

	interpret_result IRes = PerformNativeFunctionCall(data->VM, data->FnTagged, -1, SliceFromArray(Args));

	value r = IRes.Result;
	if(IRes.Kind == INTERPRET_RUNTIME_ERROR)
		r = {};

	char ret = 'v';
	Assert(FnT->Function.Returns.Count <= 1);
	if(FnT->Function.Returns.Count == 1)
	{
		r.Type = FnT->Function.Returns[0];
		const type *T = GetType(FnT->Function.Returns[0]);
		switch(T->Kind)
		{
			case TypeKind_Basic:
			{
				switch (T->Basic.Kind)
				{
					case Basic_bool:
					{
						result->B = r.u8;
						ret = 'B';
					} break;
					case Basic_u8:
					{
						result->C = r.u8;
						ret = 'C';
					} break;
					case Basic_u16:
					{
						result->S = r.u16;
						ret = 'S';
					} break;
					case Basic_u32:
					{
						result->I = r.u32;
						ret = 'I';
					} break;
					case Basic_u64:
					{
						result->L = r.u64;
						ret = 'L';
					} break;
					case Basic_i8:
					{
						result->c = r.i8;
						ret = 'c';
					} break;
					case Basic_i16:
					{
						result->s = r.i16;
						ret = 's';
					} break;
					case Basic_i32:
					{
						result->i = r.i32;
						ret = 'i';
					} break;
					case Basic_i64:
					{
						result->l = r.i64;
						ret = 'l';
					} break;
					case Basic_f32:
					{
						result->f = r.f32;
						ret = 'f';
					} break;
					case Basic_f64:
					{
						result->d = r.f64;
						ret = 'd';
					} break;
					case Basic_type:
					case Basic_int:
					{
						int RegisterSize = GetRegisterTypeSize() / 8;
						switch(RegisterSize)
						{
							case 8: result->l = r.i64; ret = 'l'; break;
							case 4: result->i = r.i32; ret = 'i'; break;
							case 2: result->s = r.i16; ret = 's'; break;
							default: unreachable;
						}
					} break;
					case Basic_uint:
					{
						int RegisterSize = GetRegisterTypeSize() / 8;
						switch(RegisterSize)
						{
							case 8: result->L = r.u64; ret = 'L'; break;
							case 4: result->I = r.u32; ret = 'I'; break;
							case 2: result->S = r.u16; ret = 'S'; break;
							default: unreachable;
						}
					} break;
					case Basic_string:
					case Basic_UntypedFloat:
					case Basic_UntypedInteger:
					case Basic_auto:
					case Basic_module:
					case Basic_error:
					Assert(false);
				}
			} break;
			case TypeKind_Pointer:
			{
				// @TODO: returning callbacks
				result->p = r.ptr;
				ret = 'p';
			} break;
			case TypeKind_Array:
			case TypeKind_Slice:
			case TypeKind_Struct:
			default:
			{
				LDEBUG("%s", GetTypeName(T));
				unreachable;
			}
		}
	}

	return ret;
}

DCaggr *MakeAggr(const type *T, dynamic<DCaggr*> AggrToFree)
{
	DCaggr *Aggr = dcNewAggr(T->Struct.Members.Count, GetTypeSize(T));

	if(T->Kind == TypeKind_Struct)
	{
		ForArray(Idx, T->Struct.Members)
		{
			auto it = T->Struct.Members[Idx];
			auto MemT = GetType(it.Type);
			DCaggr *ExtraArg = NULL;
			int NumberOfElems = 1;
			char Sig = GetSigChar(MemT, &NumberOfElems, &ExtraArg, AggrToFree);

			dcAggrField(Aggr, Sig, GetStructMemberOffset(T, Idx), NumberOfElems, ExtraArg);
		}
	}
	else if(T->Kind == TypeKind_Slice)
	{
		char First = GetSigChar(GetType(Basic_int), NULL, NULL, AggrToFree);
		char Second = DC_SIGCHAR_POINTER;
		dcAggrField(Aggr, First, 0, 0);
		dcAggrField(Aggr, Second, GetRegisterTypeSize()/8, 0);
	}
	else if(IsString(T))
	{
		char First = GetSigChar(GetType(Basic_int), NULL, NULL, AggrToFree);
		char Second = DC_SIGCHAR_STRING;
		dcAggrField(Aggr, First, 0, 0);
		dcAggrField(Aggr, Second, GetRegisterTypeSize()/8, 0);
	}

	dcCloseAggr(Aggr);
	AggrToFree.Push(Aggr);
	return Aggr;
}

DCaggr *MakeAggr(u32 TIdx, dynamic<DCaggr*> AggrToFree)
{
	const type *T = GetType(TIdx);
	return MakeAggr(T, AggrToFree);
}

#if defined(__i386__) || defined(_M_IX86)
#   define HOST_X86_32 1
#else
#   define HOST_X86_32 0
#endif

#if defined(__x86_64__) || defined(_M_X64) || defined(_M_AMD64)
#   define HOST_X86_64 1
#else
#   define HOST_X86_64 0
#endif

bool CCToDyncall(function_call_conv CC, DCint *Out)
{
	*Out = DC_CALL_C_DEFAULT;
	switch (CC)
	{
		case CallConv_RVC:
		case CallConv_Default:
		*Out = DC_CALL_C_DEFAULT;
		return true;

		case CallConv_CDecl:
#if HOST_X86_32
		*Out = DC_CALL_C_X86_CDECL;
#endif
		return true;

		case CallConv_StdCall:
#if HOST_X86_32
		*Out = DC_CALL_C_X86_WIN32_STD;
#endif
		return true;

		case CallConv_FastCall:
#if HOST_X86_32
		*Out = DC_CALL_C_X86_WIN32_FAST_MS;
#endif
		return true;

		case CallConv_ThisCall:
		*Out = DC_CALL_C_DEFAULT_THIS;
		return true;

		case CallConv_SystemV:
#if HOST_X86_64
		*Out = DC_CALL_C_X64_SYSV;
		return true;
#else
		return false;
#endif

		case CallConv_Microsoft:
#if HOST_X86_64
		*Out = DC_CALL_C_X64_WIN64;
		return true;
#else
		return false;
#endif


		case CallConv_VectorCall:
		/*
		   No dyncall vectorcall mode.
		   */
		return false;
	}
	return false;
}

bool IsTypeInvalidForForeignCallback(const type *T)
{
	switch(T->Kind)
	{
		case TypeKind_Basic:
		{
			switch(T->Basic.Kind)
			{
				case Basic_string:
				case Basic_UntypedFloat:
				case Basic_UntypedInteger:
				case Basic_auto:
				case Basic_module:
				case Basic_error:
				return true;
				default: break;
			}
		} break;
		case TypeKind_Pointer: break;
		default:
		{
			return true;
		} break;
	}
	return false;
}

bool CheckFunctionValidForeignCallback(interpreter *VM, const type *T)
{
	Assert(T->Kind == TypeKind_Function);
	for(int ArgI = 0; ArgI < T->Function.ArgCount; ++ArgI)
	{
		u32 ArgTi = T->Function.Args[ArgI];
		const type *ArgT = GetType(ArgTi);
		if(IsTypeInvalidForForeignCallback(ArgT))
		{
			RaiseError(false, *VM->ErrorInfo.Peek(), "Invalid function passed as a foreign callback, it contains an argument of type %s. Only basic types and pointers are allowed in this context.", GetTypeName(ArgT));
			return false;
		}
	}
	if(T->Function.Returns.Count > 1)
	{
		RaiseError(false, *VM->ErrorInfo.Peek(), "Invalid function passed as a foreign callback, it contains multiple return values, which is invalid in this context.");
		return false;
	}
	if(T->Function.Returns.Count == 1)
	{
		const type *RetT = GetType(T->Function.Returns[0]);
		if(IsTypeInvalidForForeignCallback(RetT))
		{
			RaiseError(false, *VM->ErrorInfo.Peek(), "Invalid function passed as a foreign callback, it returns a value of type %s. Only basic types and pointers are allowed in this context.", GetTypeName(RetT));
			return false;
		}
	}
	return true;
}

char DyncallSigForType(const type *T)
{
	switch(T->Kind)
	{
		case TypeKind_Basic:
		{
			switch (T->Basic.Kind)
			{
				case Basic_bool:
				return 'B';
				break;
				case Basic_u8:
				return 'C';
				break;
				case Basic_u16:
				return 'S';
				break;
				case Basic_u32:
				return 'I';
				break;
				case Basic_u64:
				return 'L';
				break;
				case Basic_i8:
				return 'c';
				break;
				case Basic_i16:
				return 's';
				break;
				case Basic_i32:
				return 'i';
				break;
				case Basic_i64:
				return 'l';
				break;
				case Basic_f32:
				return 'f';
				break;
				case Basic_f64:
				return 'd';
				break;
				case Basic_type:
				case Basic_int:
				{
					int RegisterSize = GetRegisterTypeSize() / 8;
					switch(RegisterSize)
					{
						case 8: return 'l'; break;
						case 4: return 'i'; break;
						case 2: return 's'; break;
						default: unreachable;
					}
				} break;
				case Basic_uint:
				{
					int RegisterSize = GetRegisterTypeSize() / 8;
					switch(RegisterSize)
					{
						case 8: return 'L'; break;
						case 4: return 'I'; break;
						case 2: return 'S'; break;
						default: unreachable;
					}
				} break;
				case Basic_string:
				case Basic_UntypedFloat:
				case Basic_UntypedInteger:
				case Basic_auto:
				case Basic_module:
				case Basic_error:
				unreachable;
			}
		} break;
		case TypeKind_Pointer:
		{
			return 'p';
		} break;
		default: unreachable;
	}
	return 'v';
}

string DyncallWriteSignature(binary_stack *Alloc, const type *T)
{
	Assert(T->Kind == TypeKind_Function);
	auto b = MakeBuilder();
	for(int ArgI = 0; ArgI < T->Function.ArgCount; ++ArgI)
	{
		u32 ArgTi = T->Function.Args[ArgI];
		const type *ArgT = GetType(ArgTi);
		b += DyncallSigForType(ArgT);
	}
	b += ')';
	if(T->Function.Returns.Count == 0)
		b += 'v';
	else
		b +=  DyncallSigForType(GetType(T->Function.Returns[0]));

	void *Mem = Alloc->Allocate(b.Size+1);
	return MakeString(b, Mem);
}

value PerformForeignFunctionCall(interpreter *VM, call_info *Info, value *Operand)
{
	Assert(Operand->ptr);
	const type *FnT = GetType(Operand->Type);
	if(FnT->Kind == TypeKind_Pointer)
		FnT = GetType(FnT->Pointer.Pointed);

	Assert(FnT->Kind == TypeKind_Function);
	
	dynamic<DCaggr*> Aggrs = {};

	DCCallVM *dc = dcNewCallVM(KB(8));
	if(Info->Args.Count >= FnT->Function.ArgCount)
	{
		dcMode(dc, DC_CALL_C_ELLIPSIS);
	}
	else
	{
		DCint Call;
		if(!CCToDyncall(FnT->Function.Conv, &Call))
		{
			RaiseError(false, *VM->ErrorInfo.Peek(), "Cannot perform a dynamic call on the passed function's calling convention from this host machine, they are incompatible.");
			value V = {};
			V.Type = Basic_error;
			dcFree(dc);
			return V;
		}
	}
	dcReset(dc);

	if(FnT->Function.Returns.Count == 1)
	{
		const type *Ret = GetType(FnT->Function.Returns[0]);
		if(IsString(Ret))
		{
			DCaggr *Aggr = MakeAggr(Ret, Aggrs);
			dcBeginCallAggr(dc, Aggr);
		}
		else if(Ret->Kind == TypeKind_Slice)
		{
			DCaggr *Aggr = MakeAggr(Ret, Aggrs);
			dcBeginCallAggr(dc, Aggr);
		}
		else if(Ret->Kind == TypeKind_Struct)
		{
			DCaggr *Aggr = MakeAggr(Ret, Aggrs);
			dcBeginCallAggr(dc, Aggr);
		}
	}

	void *Mem = VM->StackAllocator.Push(KB(16));
	binary_stack Stack = {};
	Stack.Memory = Mem;
	Stack.MaxMem = KB(16);
	bool EncounteredError = false;
	dynamic<DCCallback *> ToFreeCallbacks = {};

	bool SetVarArg = false;
	for(int i = 0; i < Info->Args.Count; ++i)
	{
		if(EncounteredError)
			break;
		const value *Arg = VM->Registers.GetValue(Info->Args[i]);
		u32 TIdx = INVALID_TYPE;
		if(i >= FnT->Function.ArgCount)
		{
			if(!SetVarArg)
			{
				dcMode(dc, DC_CALL_C_ELLIPSIS_VARARGS);
				SetVarArg = true;
			}
			TIdx = Arg->Type;
		}
		else
		{
			TIdx = FnT->Function.Args[i];
		}

		const type *T = GetType(TIdx);
		if(T->Kind == TypeKind_Enum)
			T = GetType(T->Enum.Type);

		switch(T->Kind)
		{
			case TypeKind_Basic:
			{
				switch (T->Basic.Kind)
				{
					case Basic_bool:
					{
						dcArgBool(dc, Arg->u8);
					} break;
					case Basic_u8:
					{
						dcArgChar(dc, Arg->u8);
					} break;
					case Basic_u16:
					{
						dcArgShort(dc, Arg->u16);
					} break;
					case Basic_u32:
					{
						// @TODO: might be wrong
						dcArgInt(dc, Arg->u32);
					} break;
					case Basic_u64:
					{
						dcArgLongLong(dc, Arg->u64);
					} break;
					case Basic_i8:
					{
						dcArgChar(dc, Arg->i8);
					} break;
					case Basic_i16:
					{
						dcArgShort(dc, Arg->i16);
					} break;
					case Basic_i32:
					{
						// @TODO: might be wrong
						dcArgInt(dc, Arg->i32);
					} break;
					case Basic_i64:
					{
						dcArgLongLong(dc, Arg->i64);
					} break;
					case Basic_f32:
					{
						dcArgFloat(dc, Arg->f32);
					} break;
					case Basic_f64:
					{
						dcArgDouble(dc, Arg->f64);
					} break;
					case Basic_type:
					case Basic_int:
					{
						int RegisterSize = GetRegisterTypeSize() / 8;
						switch(RegisterSize)
						{
							case 8: dcArgLongLong(dc, Arg->i64); break;
							case 4: dcArgInt(dc, Arg->i64); break;
							case 2: dcArgShort(dc, Arg->i64); break;
							default: unreachable;
						}
					} break;
					case Basic_uint:
					{
						int RegisterSize = GetRegisterTypeSize() / 8;
						switch(RegisterSize)
						{
							case 8: dcArgLongLong(dc, Arg->u64); break;
							case 4: dcArgInt(dc, Arg->u64); break;
							case 2: dcArgShort(dc, Arg->u64); break;
							default: unreachable;
						}
					} break;
					case Basic_string:
					{
						DCaggr *StrT = MakeAggr(Basic_string, Aggrs);
						dcArgAggr(dc, StrT, Arg->ptr);
					} break;
					case Basic_UntypedFloat:
					case Basic_UntypedInteger:
					case Basic_auto:
					case Basic_module:
					case Basic_error:
					Assert(false);
				}
			} break;
			case TypeKind_Slice:
			case TypeKind_Struct:
			{
				DCaggr *Aggr = MakeAggr(T, Aggrs);
				dcArgAggr(dc, Aggr, Arg->ptr);
			} break;
			case TypeKind_Pointer:
			{
				if(T->Pointer.Pointed != INVALID_TYPE && GetType(T->Pointer.Pointed)->Kind == TypeKind_Function && IsPointerTagged(Arg->ptr))
				{
					if(!CheckFunctionValidForeignCallback(VM, T))
					{
						EncounteredError = true;
						break;
					}
					string Signature = DyncallWriteSignature(&Stack, T);
					auto data = (call_back_data *)Stack.Allocate(sizeof(call_back_data));
					data->VM = VM;
					data->FnTagged = Arg->ptr;
					auto cb = dcbNewCallback(Signature.Data, DynCallbackHandler, data);
					dcArgPointer(dc, cb);
					ToFreeCallbacks.Push(cb);
				}
				dcArgPointer(dc, Arg->ptr);
			} break;
			case TypeKind_Array:
			{
				dcArgPointer(dc, Arg->ptr);
			} break;
			default:
			{
				LDEBUG("%s", GetTypeName(T));
				unreachable;
			}
		}
	}

	value Result = {};
	if(EncounteredError)
	{}
	else if(FnT->Function.Returns.Count == 0)
	{
		dcCallVoid(dc, Operand->ptr);
	}
	else if(FnT->Function.Returns.Count == 1)
	{
		Result.Type = FnT->Function.Returns[0];
		const type *Ret = GetType(FnT->Function.Returns[0]);
		switch(Ret->Kind)
		{
			case TypeKind_Basic:
			{
				if(Ret->Basic.Kind == Basic_bool)
				{
					Result.u8 = dcCallBool(dc, Operand->ptr);
				}
				else if(Ret->Basic.Kind == Basic_f32)
				{
					Result.f32 = dcCallFloat(dc, Operand->ptr);
				}
				else if(Ret->Basic.Kind == Basic_f64)
				{
					Result.f64 = dcCallDouble(dc, Operand->ptr);
				}
				else if(Ret->Basic.Kind == Basic_string)
				{
					void *Ptr = VM->Stack.Peek().Allocate(GetTypeSize(Basic_string));
					DCaggr *Aggr = MakeAggr(Ret, Aggrs);
					Result.ptr = dcCallAggr(dc, Operand->ptr, Aggr, Ptr);
				}
				else
				{
					uint Size = GetTypeSize(Ret);
					if(Ret->Basic.Flags & BasicFlag_Unsigned)
					{
						switch(Size)
						{
							case 1:
							Result.u8 = dcCallChar(dc, Operand->ptr); break;
							case 2:
							Result.u16 = dcCallShort(dc, Operand->ptr); break;
							case 4:
							// @TODO: might be wrong
							Result.u32 = dcCallInt(dc, Operand->ptr); break;
							case 8:
							Result.u64 = dcCallLongLong(dc, Operand->ptr); break;
						}
					}
					else
					{
						switch(Size)
						{
							case 1:
							Result.i8 = dcCallChar(dc, Operand->ptr); break;
							case 2:
							Result.i16 = dcCallShort(dc, Operand->ptr); break;
							case 4:
							// @TODO: might be wrong
							Result.i32 = dcCallInt(dc, Operand->ptr); break;
							case 8:
							Result.i64 = dcCallLongLong(dc, Operand->ptr); break;
						}
					}
				}
			} break;
			case TypeKind_Struct:
			case TypeKind_Slice:
			{
				void *Ptr = VM->Stack.Peek().Allocate(GetTypeSize(Ret));
				DCaggr *Aggr = MakeAggr(Ret, Aggrs);
				Result.ptr = dcCallAggr(dc, Operand->ptr, Aggr, Ptr);
			} break;
			case TypeKind_Pointer:
			{
				Result.ptr = dcCallPointer(dc, Operand->ptr);
			} break;
			default: unreachable;
		}
	}
	else
	{
		RaiseError(false, *VM->ErrorInfo.Peek(), "Trying to call a foreign function with multiple return values is invalid.");
		EncounteredError = true;
	}


	For(ToFreeCallbacks)
	{
		dcbFreeCallback(*it);
	}
	For(Aggrs)
	{
		dcFreeAggr(*it);
	}
	Aggrs.Free();
	dcFree(dc);
	VM->StackAllocator.Pop();
	if(EncounteredError)
	{
		value V = {};
		V.Type = Basic_error;
		return V;
	}
	return Result;
}

b32 IsBitCastPreAllocated(const type *T)
{
	if(T->Kind == TypeKind_Vector)
		return false;

	return T->Kind != TypeKind_Basic || IsString(T);
}

void CopyInt(value *Result, value *Value, const type *From, const type *To)
{
	if(HasBasicFlag(From, BasicFlag_Unsigned))
	{
		if(HasBasicFlag(To, BasicFlag_Unsigned))
		{
			Result->u64 = Value->u64;
		}
		else
		{
			Result->i64 = Value->u64;
		}
	}
	else
	{
		if(HasBasicFlag(To, BasicFlag_Unsigned))
		{
			Result->u64 = Value->i64;
		}
		else
		{
			Result->i64 = Value->i64;
		}
	}
}

void CastExt(value *Result, value *Value, const type *From, const type *To)
{
	// float
	if(To->Basic.Flags & BasicFlag_Float)
	{
		Result->f64 = Value->f32;
	}
	else
	{
		// @TODO:?
		CopyInt(Result, Value, From, To);
	}
}

void CastTrunc(value *Result, value *Value, const type *From, const type *To)
{
	if(To->Basic.Flags & BasicFlag_Float)
	{
			Result->f32 = Value->f64;
	}
	else
	{
		CopyInt(Result, Value, From, To);
	}

}

void CastFloatInt(value *Result, value *Value, const type *From, const type *To)
{
	if(From->Basic.Flags & BasicFlag_Float)
	{
		if(To->Basic.Flags & BasicFlag_Unsigned)
		{
			if(From->Basic.Kind == Basic_f32)
			{
				Result->u64 = Value->f32;
			}
			else
			{
				Result->u64 = Value->f64;
			}
		}
		else
		{
			if(From->Basic.Kind == Basic_f32)
			{
				Result->i64 = Value->f32;
			}
			else
			{
				Result->i64 = Value->f64;
			}
		}
	}
	else if(To->Basic.Flags & BasicFlag_Float)
	{
		if(From->Basic.Flags & BasicFlag_Unsigned)
		{
			if(To->Basic.Kind == Basic_f32)
			{
				Result->f32 = Value->u64;
			}
			else
			{
				Result->f64 = Value->u64;
			}
		}
		else
		{
			if(To->Basic.Kind == Basic_f32)
			{
				Result->f32 = Value->i64;
			}
			else
			{
				Result->f64 = Value->i64;
			}
		}
	}
	else
	{
		unreachable;
	}
}

value PerformCast(value *Value, const type *From, u32 ToIdx, b32 IsBitCast, void *PreallocatedMemory=NULL)
{
	const type *To = GetType(ToIdx);
	if(From->Kind == TypeKind_Enum)
	{
		From = GetType(From->Enum.Type);
	}
	if(To->Kind == TypeKind_Enum)
	{
		To = GetType(To->Enum.Type);
	}

	value Result = {};
	Result.Type = ToIdx;
	if(PreallocatedMemory != NULL)
		Result.ptr = PreallocatedMemory;

	switch(To->Kind)
	{
		case TypeKind_Invalid:
		{
			unreachable;
		} break;
		case TypeKind_Basic:
		{
			switch(To->Basic.Kind)
			{
				case Basic_UntypedFloat:
				case Basic_UntypedInteger:
				case Basic_auto:
				case Basic_module:
				case Basic_error:
				unreachable;
				case Basic_bool:
				{
					if(IsBitCast)
						bool_bit_cast_fn(&Result, Value);
					else
						bool_cast_fn(&Result, Value);
				} break;
				case Basic_u8:
				{
					if(IsBitCast)
						u8_bit_cast_fn(&Result, Value);
					else
						u8_cast_fn(&Result, Value);
				} break;
				case Basic_u16:
				{
					if(IsBitCast)
						u16_bit_cast_fn(&Result, Value);
					else
						u16_cast_fn(&Result, Value);
				} break;
				case Basic_u32:
				{
					if(IsBitCast)
						u32_bit_cast_fn(&Result, Value);
					else
						u32_cast_fn(&Result, Value);
				} break;
				case Basic_uint:
				case Basic_u64:
				{
					if(IsBitCast)
						u64_bit_cast_fn(&Result, Value);
					else
						u64_cast_fn(&Result, Value);
				} break;
				case Basic_i8:
				{
					if(IsBitCast)
						i8_bit_cast_fn(&Result, Value);
					else
						i8_cast_fn(&Result, Value);
				} break;
				case Basic_i16:
				{
					if(IsBitCast)
						i16_bit_cast_fn(&Result, Value);
					else
						i16_cast_fn(&Result, Value);
				} break;
				case Basic_i32:
				{
					if(IsBitCast)
						i32_bit_cast_fn(&Result, Value);
					else
						i32_cast_fn(&Result, Value);
				} break;
				case Basic_type:
				case Basic_int:
				case Basic_i64:
				{
					if(IsBitCast)
						i64_bit_cast_fn(&Result, Value);
					else
						i64_cast_fn(&Result, Value);
				} break;
				case Basic_f32:
				{
					if(IsBitCast)
						f32_bit_cast_fn(&Result, Value);
					else
						f32_cast_fn(&Result, Value);
				} break;
				case Basic_f64:
				{
					if(IsBitCast)
						f64_bit_cast_fn(&Result, Value);
					else
						f64_cast_fn(&Result, Value);
				} break;
				case Basic_string:
				{
					Assert(IsBitCast);
					ptr_bit_cast_fn(&Result, Value);
				} break;
			}
		} break;
		case TypeKind_Pointer:
		{
			if(IsBitCast)
			{
				ptr_bit_cast_fn(&Result, Value);
			}
			else
			{
				ptr_cast_fn(&Result, Value);
			}
		} break;
		case TypeKind_Vector:
		{
			Assert(IsBitCast);
			switch(To->Vector.Kind)
			{
				case Vector_Int:
				{
					if(To->Vector.ElementCount == 2)
					{
						ivec2_bit_cast_fn(&Result, Value);
					}
					else
					{
						ivec_bit_cast_fn(&Result, Value);
					}
				} break;
				case Vector_Float:
				{
					if(To->Vector.ElementCount == 2)
					{
						fvec2_bit_cast_fn(&Result, Value);
					}
					else
					{
						fvec_bit_cast_fn(&Result, Value);
					}
				} break;
			}
		} break;
		default:
		{
			Assert(IsBitCast);
			ptr_bit_cast_fn(&Result, Value);
		} break;
	}


	return Result;
}

value Load(interpreter *VM, value *Value, u32 TypeIdx, b32 *NoResult, u32 ResultReg)
{
	value R = {};
	R.Type = TypeIdx;
	const type *T = GetType(TypeIdx);
	if(T->Kind == TypeKind_Enum)
	{
		T = GetType(T->Enum.Type);
	}
	switch(T->Kind)
	{
		case TypeKind_Basic:
		{
			switch(T->Basic.Kind)
			{
				case Basic_bool:
				case Basic_u8:
				{
					R.u8 = *(u8 *)Value->ptr;
				} break;
				case Basic_u16:
				{
					R.u16 = *(u16 *)Value->ptr;
				} break;
				case Basic_u32:
				{
					R.u32 = *(u32 *)Value->ptr;
				} break;
				case Basic_u64:
				{
					R.u64 = *(u64 *)Value->ptr;
				} break;

				case Basic_i8:
				{
					R.i8 = *(i8 *)Value->ptr;
				} break;
				case Basic_i16:
				{
					R.i16 = *(i16 *)Value->ptr;
				} break;
				case Basic_i32:
				{
					R.i32 = *(i32 *)Value->ptr;
				} break;
				case Basic_i64:
				{
					R.i64 = *(i64 *)Value->ptr;
				} break;

				case Basic_type:
				case Basic_int:
				{
					R.i64 = *(ssize_t *)Value->ptr;
				} break;
				case Basic_uint:
				{
					R.u64 = *(size_t *)Value->ptr;
				} break;

				case Basic_f32:
				{
					R.f32 = *(f32 *)Value->ptr;
				} break;
				case Basic_f64:
				{
					R.f64 = *(f64 *)Value->ptr;
				} break;

				case Basic_string:
				{
					*NoResult = true;
					uint Size = (GetRegisterTypeSize()/8) * 2;
					if(ResultReg==-1)
					{
						R.ptr = VM->Stack.Peek().Allocate(Size);
						memcpy(R.ptr, Value->ptr, Size);
					}
					else
					{
						value *Result = VM->Registers.GetValue(ResultReg);
						memcpy(Result->ptr, Value->ptr, Size);
					}
				} break;

				default: 
				{
					LERROR("%s", GetTypeName(T));
					Assert(false);
				} break;
			}
		} break;
		case TypeKind_Pointer:
		{
			R.ptr = *(void **)Value->ptr;
		} break;
		case TypeKind_Struct:
		case TypeKind_Array:
		{
			*NoResult = true;
			uint Size = GetTypeSize(T);
			if(ResultReg==-1)
			{
				R.ptr = VM->Stack.Peek().Allocate(Size);
				memcpy(R.ptr, Value->ptr, Size);
			}
			else
			{
				value *Result = VM->Registers.GetValue(ResultReg);
				memcpy(Result->ptr, Value->ptr, Size);
			}
		} break;
		case TypeKind_Slice:
		{
			*NoResult = true;
			uint Size = (GetRegisterTypeSize()/8) * 2;
			if(ResultReg==-1)
			{
				R.ptr = VM->Stack.Peek().Allocate(Size);
				memcpy(R.ptr, Value->ptr, Size);
			}
			else
			{
				value *Result = VM->Registers.GetValue(ResultReg);
				memcpy(Result->ptr, Value->ptr, Size);
			}
		} break;
		case TypeKind_Vector:
		{
			if(T->Vector.ElementCount == 2)
			{
				switch(T->Vector.Kind)
				{
					case Vector_Int:
					{
						memcpy(R.ivec2, Value->ptr, 8);
					} break;
					case Vector_Float:
					{
						memcpy(R.fvec2, Value->ptr, 8);
					} break;
				}
			}
			else
			{
				switch(T->Vector.Kind)
				{
					case Vector_Int:
					{
						R.ivec = _mm_load_si128((__m128i *)Value->ptr);
					} break;
					case Vector_Float:
					{
						R.fvec = _mm_load_ps((float *)Value->ptr);
					} break;
				}
			}
		} break;
		case TypeKind_Function:
		{
			R.Type = GetPointerTo(TypeIdx);
			R.ptr = Value->ptr;
		} break;
		default:
		{
			LDEBUG("%s", GetTypeName(T));

			unreachable;
		} break;
	}
	return R;
}

void Store(interpreter *VM, value *Ptr, value *Value, u32 TypeIdx)
{
	UNUSED(VM);

	const type *Type = GetType(TypeIdx);
	if(Type->Kind == TypeKind_Enum)
	{
		TypeIdx = Type->Enum.Type;
		Type = GetType(TypeIdx);
	}
	int TypeSize = GetTypeSize(Type);
	if(IsLoadableType(Type))
	{
		switch(Type->Kind)
		{
			case TypeKind_Basic:
			{
				switch(Type->Basic.Kind)
				{
					case Basic_auto:
					case Basic_module:
					case Basic_string:
					case Basic_UntypedFloat:
					case Basic_UntypedInteger:
					case Basic_error:
					unreachable;
					case Basic_type:
					case Basic_int:
					{
						*(ssize_t *)Ptr->ptr = Value->i64;
					} break;
					case Basic_uint:
					{
						*(size_t *)Ptr->ptr = Value->u64;
					} break;
					case Basic_f32:
					{
						*(f32 *)Ptr->ptr = Value->f32;
					} break;
					case Basic_f64:
					{
						*(f64 *)Ptr->ptr = Value->f64;
					} break;
					case Basic_bool:
					{
						*(u8 *)Ptr->ptr = Value->u8;
					} break;
					case Basic_u8:
					{
						*(u8 *)Ptr->ptr = Value->u8;
					} break;
					case Basic_u16:
					{
						*(u16 *)Ptr->ptr = Value->u16;
					} break;
					case Basic_u32:
					{
						*(u32 *)Ptr->ptr = Value->u32;
					} break;
					case Basic_u64:
					{
						*(u64 *)Ptr->ptr = Value->u64;
					} break;
					case Basic_i8:
					{
						*(i8 *)Ptr->ptr = Value->i8;
					} break;
					case Basic_i16:
					{
						*(i16 *)Ptr->ptr = Value->i16;
					} break;
					case Basic_i32:
					{
						*(i32 *)Ptr->ptr = Value->i32;
					} break;
					case Basic_i64:
					{
						*(i64 *)Ptr->ptr = Value->i64;
					} break;
				}
			} break;
			case TypeKind_Pointer:
			{
				*(void **)Ptr->ptr = Value->ptr;
			} break;
			case TypeKind_Vector:
			{
				switch(Type->Vector.Kind)
				{
					case Vector_Int:
					{
						if(Type->Vector.ElementCount == 2)
						{
							memcpy(Ptr->ptr, Value->ivec2, 8);
						}
						else
						{
							_mm_store_si128((__m128i *)Ptr->ptr, Value->ivec);
						}
					} break;
					case Vector_Float:
					{
						if(Type->Vector.ElementCount == 2)
						{
							memcpy(Ptr->ptr, Value->fvec2, 8);
						}
						else
						{
							_mm_store_ps((float *)Ptr->ptr, Value->fvec);
						}
					} break;
				}
			} break;
			default: 
			{
				LDEBUG("%s", GetTypeName(Type));
				unreachable;
			}
		}
	}
	else if(Type->Kind == TypeKind_Function)
	{
		Ptr->ptr = Value->ptr;
	}
	else
	{
		memcpy(Ptr->ptr, Value->ptr, TypeSize);
	}
	//if(Type->Kind == TypeKind_Basic)
	//{
	//	int TypeSize = GetTypeSize(Type);
	//	if(Type->Basic.Kind == Basic_cstring || Type->Basic.Kind == Basic_string)
	//		*(void **)Ptr->ptr = Value->ptr;
	//	else
	//		memcpy(Ptr->ptr, &Value->u64, TypeSize);
	//}
	//else if(Type->Kind == TypeKind_Pointer)
	//{
	//	*(void **)Ptr->ptr = Value->ptr;
	//}
	//else
	//{
	//	memcpy(Ptr->ptr, Value->ptr, GetTypeSize(Type));
	//}

}

void *IndexVM(interpreter *VM, value *Operand, u32 Right, u32 TypeIdx, u32 *OutType, b32 UseConstant = false)
{
	void *Result = NULL;
	const type *Type = GetType(TypeIdx);
	switch(Type->Kind)
	{
		case TypeKind_Array:
		{
			int TypeSize = GetTypeSize(Type->Array.Type);
			*OutType = Type->Array.Type;
			if(UseConstant)
			{
				Result = ((u8 *)Operand->ptr) + (TypeSize * Right);
			}
			else
			{
				value *Index = VM->Registers.GetValue(Right);
				const type *IT = IfEnumGetUnderlying(GetType(Index->Type));
				Assert(HasBasicFlag(IT, BasicFlag_Integer));
				if(HasBasicFlag(IT, BasicFlag_Unsigned))
				{
					Result = ((u8 *)Operand->ptr) + (TypeSize * Index->u64);
				}
				else
				{
					Result = ((u8 *)Operand->ptr) + (TypeSize * Index->i64);
				}
			}
		} break;
		case TypeKind_Struct:
		{
			int Offset = GetStructMemberOffset(Type, Right);
			*OutType = Type->Struct.Members[Right].Type;
			Result = ((u8 *)Operand->ptr) + Offset;
		} break;
		case TypeKind_Pointer:
		{
			int TypeSize = GetTypeSize(Type->Pointer.Pointed);
			*OutType = Type->Pointer.Pointed;

			if(UseConstant)
			{
				Result = ((u8 *)Operand->ptr) + (TypeSize * Right);
			}
			else
			{
				value *Index = VM->Registers.GetValue(Right);
				const type *IdxT = IfEnumGetUnderlying(GetType(Index->Type));
				Assert(HasBasicFlag(IdxT, BasicFlag_Integer));
				if(HasBasicFlag(IdxT, BasicFlag_Unsigned))
					Result = ((u8 *)Operand->ptr) + (TypeSize * Index->u64);
				else
					Result = ((u8 *)Operand->ptr) + (TypeSize * Index->i64);
			}
		} break;
		case TypeKind_Basic:
		{
			if(HasBasicFlag(Type, BasicFlag_String))
			{
				int Offset = Right * GetRegisterTypeSize() / 8;
				Result = ((u8 *)Operand->ptr) + Offset;

				if(Right == 1)
					*OutType = GetPointerTo(Basic_u8);
				else
					*OutType = Basic_int;
			}
			else
				unreachable;
		} break;
		case TypeKind_Slice:
		{
			int Offset = Right * GetRegisterTypeSize() / 8;
			Result = ((u8 *)Operand->ptr) + Offset;

			if(Right == 1)
				*OutType = GetPointerTo(Type->Slice.Type);
			else
				*OutType = Basic_int;
		} break;
		default: unreachable;
	}

	return Result;
}


#define OpTempFn(Result, Left, Right, Type, Fn) \
	if(Type->Kind == TypeKind_Basic) \
{ \
	switch(Type->Basic.Kind) \
	{ \
		default: unreachable; \
		case Basic_bool: \
		case Basic_u8: \
					   { \
						   Fn(&Result.u8, Left->u8, Right->u8, Type); \
					   } break; \
		case Basic_u16: \
						{ \
							Fn(&Result.u16, Left->u16, Right->u16, Type); \
						} break; \
		case Basic_u32: \
						{ \
							Fn(&Result.u32, Left->u32, Right->u32, Type); \
						} break; \
		case Basic_uint: \
		case Basic_u64: \
						{ \
							Fn(&Result.u64, Left->u64, Right->u64, Type); \
						} break; \
		case Basic_i8: \
					   { \
						   Fn(&Result.i8, Left->i8, Right->i8, Type); \
					   } break; \
		case Basic_i16: \
						{ \
							Fn(&Result.i16, Left->i16, Right->i16, Type); \
						} break; \
		case Basic_i32: \
						{ \
							Fn(&Result.i32, Left->i32, Right->i32, Type); \
						} break; \
		case Basic_int: \
		case Basic_type: \
		case Basic_i64: \
						{ \
							Fn(&Result.i64, Left->i64, Right->i64, Type); \
						} break; \
		case Basic_f32: \
						{ \
							Fn(&Result.f32, Left->f32, Right->f32, Type); \
						} break; \
		case Basic_f64: \
						{ \
							Fn(&Result.f64, Left->f64, Right->f64, Type); \
						} break; \
	} \
} \
else \
{ \
	Assert(Type->Kind == TypeKind_Vector); \
	switch(Type->Vector.Kind) \
	{ \
		case Vector_Int: \
						 { \
							 if(Type->Vector.ElementCount == 2) \
							 { \
								 Fn((i32 **)&Result.ivec2, Left->ivec2, Right->ivec2, Type); \
							 } \
							 else \
							 { \
								 Fn(&Result.ivec, Left->ivec, Right->ivec, Type); \
							 } \
						 } break; \
		case Vector_Float: \
						   { \
							   if(Type->Vector.ElementCount == 2) \
							   { \
								   Fn((f32 **)&Result.fvec2, Left->fvec2, Right->fvec2, Type); \
							   } \
							   else \
							   { \
								   Fn(&Result.fvec, Left->fvec, Right->fvec, Type); \
							   } \
						   } break; \
	} \
}

void DoOp(interpreter *VM, instruction I, char op)
{
	value *Left  = VM->Registers.GetValue(I.Left);
	value *Right = VM->Registers.GetValue(I.Right);
	value R = {};
	R.Type = I.Type;
	const type *T = GetType(I.Type);
	switch(op)
	{
		case '+':
		{
			OpTempFn(R, Left, Right, T, DoAdd);
		} break;
		case '-':
		{
			OpTempFn(R, Left, Right, T, DoSub);
		} break;
		case '*':
		{
			OpTempFn(R, Left, Right, T, DoMul);
		} break;
		case '/':
		{
			OpTempFn(R, Left, Right, T, DoDiv);
		} break;
		case '%':
		{
			OpTempFn(R, Left, Right, T, DoMod);
		} break;
	}
	VM->Registers.AddValue(I.Result, R);
}

basic_block FindBlockByID(slice<basic_block> Blocks, int ID)
{
	ForArray(Idx, Blocks)
	{
		if(Blocks[Idx].ID == ID)
			return Blocks[Idx];
	}
	unreachable;
}

#define ALLOC(SIZE) (Globals ? ArenaAllocate(&VM->Arena, (SIZE)) : VM->Stack.Peek().Allocate((SIZE)))

void DoAllocationForInstructions(interpreter *VM, slice<instruction> Instructions, b32 Globals)
{
	For(Instructions)
	{
		switch(it->Op)
		{
			case OP_ALLOC:
			{
				const type *Type = GetType(it->Type);
				uint Size = GetTypeSize(Type);
				value Value;
				Value.Type = GetPointerTo(it->Type);
				Value.ptr = ALLOC(Size);
				VM->Registers.AddValue(it->Result, Value);
			} break;
			case OP_BITCAST:
			{
				const type *T = GetType(it->Type);
				if(IsBitCastPreAllocated(T))
				{
					value Value;
					Value.Type = it->Type;
					Value.ptr = ALLOC(GetTypeSize(it->Type));
					VM->Registers.AddValue(it->Result, Value);
				}
			} break;
			case OP_LOAD:
			{
				const type *T = GetType(it->Type);
				switch(T->Kind)
				{
					case TypeKind_Basic:
					{
						if(T->Basic.Kind != Basic_string)
							break;

						uint Size = (GetRegisterTypeSize()/8) * 2;
						value Value;
						Value.Type = Basic_string;
						Value.ptr = ALLOC(Size);
						VM->Registers.AddValue(it->Result, Value);
					} break;
					case TypeKind_Struct:
					case TypeKind_Array:
					{
						uint Size = GetTypeSize(it->Type);
						value Value;
						Value.Type = it->Type;
						Value.ptr = ALLOC(Size);
						VM->Registers.AddValue(it->Result, Value);
					} break;
					case TypeKind_Slice:
					{
						uint Size = (GetRegisterTypeSize()/8) * 2;
						value Value;
						Value.Type = it->Type;
						Value.ptr = ALLOC(Size);
						VM->Registers.AddValue(it->Result, Value);
					} break;
					default: break;
				}
			} break;
			case OP_ALLOCGLOBAL:
			{
				int Size = GetTypeSize(it->Type);
				value Result;
				Result.ptr = ArenaAllocate(&VM->Arena, Size * it->BigRegister);
				Result.Type = GetArrayType(it->Type, it->BigRegister);
				VM->Registers.AddValue(it->Result, Result);
			} break;
			case OP_CONST:
			{
				const type *Type = GetType(it->Type);
				if(IsString(Type))
				{
					const_value *Val = (const_value *)it->BigRegister;
					void *Memory = ALLOC((GetRegisterTypeSize()/8)*2);

					*(size_t *)Memory = Val->String.Data->Size;

					void *StringData = InterpreterAllocateString(VM, Val->String.Data);
					void **MemoryLocation = (void **)Memory + 1;
					*MemoryLocation = StringData;

					value Value;
					Value.Type = it->Type;
					Value.ptr  = Memory;
					VM->Registers.AddValue(it->Result, Value);
				}
				else if(IsCString(Type))
				{
					const_value *Val = (const_value *)it->BigRegister;

					value Value;
					Value.Type = it->Type;
					Value.ptr  = InterpreterAllocateString(VM, Val->String.Data);;

					VM->Registers.AddValue(it->Result, Value);
				}
			} break;
			case OP_INTRIN:
			{
				intrin_info *Info = (intrin_info *)it->Ptr;
				if(Info->Intrin == IN_GET_BUILD_ARGS)
				{
					const type *Type = GetType(it->Type);
					if(Type->Kind == TypeKind_Pointer)
						Type = GetType(Type->Pointer.Pointed);

					value *V = VM->Registers.GetValue(Info->CallInfo->Args[0]);
					u32 Out;
					auto Data = (void **)IndexVM(VM, V, 1, Type->Function.Returns[0], &Out);
					*Data = (void *)ArenaAllocate(&VM->Arena, (GetRegisterTypeSize()/4) * BuildScriptArgs.Count);
				}
			} break;
			default: break;
		}
	}
}

void DoAllocationForBlocks(interpreter *VM, slice<basic_block> Blocks, b32 Globals)
{
	ForArray(Idx, Blocks)
	{
		basic_block& Block = Blocks.Data[Idx];
		DoAllocationForInstructions(VM, SliceFromArray(Block.Code), Globals);
	}
}

int Clamp(int x, int From, int To)
{
	if(x < From) return From;
	if(x > To) return To;
	return x;
}

void PrintLocation(slice<instruction> Instructions, int InstrIdx, int BackOffset, int FrontOffset)
{
	int From = Clamp(InstrIdx-BackOffset, 0, Instructions.Count-1);
	int To = Clamp(InstrIdx+FrontOffset, 0, Instructions.Count-1);
	string_builder b = MakeBuilder();
	for(int i = From; i < To; ++i)
	{
		if(i == InstrIdx) b += " >>> ";
		DissasembleInstruction(&b, Instructions[i]);
		b += '\n';
	}
	b += '\n';
	string List = MakeString(b);
	printf("%.*s", (int)List.Size, List.Data);
}

void DoDebugPrompt(interpreter *VM, slice<instruction> Instructions, slice<basic_block> Blocks, int InstrIdx)
{
	b32 ShowLine = true;
	DebugAction Action;
	do {
		Action = DebugPrompt(VM, Instructions[InstrIdx], ShowLine, Blocks);
		ShowLine = false;
		if(Action == DebugAction_list_instructions && Instructions.Count > 0)
		{
			PrintLocation(Instructions, InstrIdx, 10, 10);
			Action = DebugAction_prompt_again;
		}
	} while(Action == DebugAction_prompt_again);
	if(Action == DebugAction_quit)
		exit(0);
	VM->PerformingDebugAction = Action;
}

struct interp_base_arg
{
	ssize_t T;
	void *Val;
};

void DoCompileTimeRaiseError(interpreter *VM, value *Fmt, value *Location)
{
	u32 FLType = FindStruct(STR_LIT("base.FileLocation"));
	Assert(!VM->ErrorInfo.IsEmpty());
	const error_info *ErrorInfo = VM->ErrorInfo.Peek();
	Assert(Fmt->Type == GetPointerTo(Basic_string));

	u32 OutT;
	interp_string *File = ((interp_string *)IndexVM(VM, Location, 0, FLType, &OutT));
	string FileAsStr = string{.Data=File->Data, .Size=File->Count};
	error_info ErrI = {};
	ErrI.Range.StartLine = *(ssize_t *)IndexVM(VM, Location, 1, FLType, &OutT);
	ErrI.Range.StartChar = *(ssize_t *)IndexVM(VM, Location, 2, FLType, &OutT);
	ErrI.Range.EndLine = ErrI.Range.StartLine;
	ErrI.Range.EndChar = ErrI.Range.StartChar+1;

	string FileName = FindFile(FileAsStr);
	ErrI.FileName = FileName.Data;
	if(FileName.Size == 0)
	{
		RaiseError(false, *ErrorInfo, "Could not locate file %.*s, passed in raise_error.", FileAsStr.Size, FileAsStr.Data);
		return;
	}

	file *Found = nullptr;
	// @THREADING: global
	for(module *M : CurrentModules)
	{
		for(file *F : M->Files)
		{
			if(F->Name == FileName)
			{
				Found = F;
				break;
			}
		}
		if(Found)
			break;
	}
	if(!Found)
	{
		RaiseError(false, *ErrorInfo, "Could not locate file %.*s, passed in raise_error.", FileAsStr.Size, FileAsStr.Data);
		return;
	}
	Assert(ArrLen(Found->Tokens) > 0);
	ErrI.Data = Found->Tokens[0].ErrorInfo.Data;

	ssize_t Count = *(ssize_t *)IndexVM(VM, Fmt, 0, Basic_string, &OutT);
	u8 *Data = *(u8 **)IndexVM(VM, Fmt, 1, Basic_string, &OutT);
	RaiseError(false, ErrI, "%.*s", Count, Data);
}

void WriteInt(value *V, size_t value)
{
	int RegisterSize = GetRegisterTypeSize() / 8;
	switch(RegisterSize)
	{
		case 8: V->i64 = value; break;
		case 4: V->i32 = value; break;
		case 2: V->i16 = value; break;
		default: unreachable;
	}
}

std::tuple<string, int> ReadStringFromCallArgs(interpreter *VM, call_info *Info, size_t ArgN)
{
	value *V = VM->Registers.GetValue(Info->Args[ArgN]);
	const type *T1 = GetType(V->Type);
	if (HasBasicFlag(T1, BasicFlag_Integer))
	{
		i64 Int = 0;
		switch(V->Type)
		{
			case Basic_i16:
			{
				Int = V->i16;
			} break;
			case Basic_i32:
			{
				Int = V->i32;
			} break;
			case Basic_i64:
			{
				Int = V->i64;
			} break;
			default:
			{
				return {STR_LIT(""), 0};
			} break;
		}
		if (Int < 0)
		{
			return {STR_LIT(""), 0};
		}
		value *Data = VM->Registers.GetValue(Info->Args[ArgN+1]);
		return {MakeString((const char *)Data->ptr, (size_t)Int), 2};
	}

	interp_string *s = (interp_string *)V->ptr;
	return {MakeString(s->Data, s->Count), 1};
}

interpret_result Run(interpreter *VM, slice<basic_block> OptionalBlocks, slice<value> OptionalArgs)
{
	int LastCStringLocation = -1;
	bool LastValIsCString = false;
	ForArray(InstrIdx, VM->Executing->Code)
	{
		LastValIsCString = false;
		VM->AtInstructionIndex = InstrIdx;

		instruction I = VM->Executing->Code[InstrIdx];
		if(VM->PerformingDebugAction == DebugAction_break)
		{
			DoDebugPrompt(VM, VM->Executing->Code, OptionalBlocks, InstrIdx);
		}
		if(VM->PerformingDebugAction == DebugAction_step_instruction)
		{
			VM->PerformingDebugAction = DebugAction_break;
			//PrintLocation(VM->Executing->Code, InstrIdx+1, 1, 2);
		}

		switch(I.Op)
		{
			case OP_NOP:
			{
			} break;
			case OP_INTRIN:
			{
				intrin_info *Info = (intrin_info *)I.Ptr;
				switch(Info->Intrin)
				{
					case IN_NOT_INTRIN:
					{
					} break;
					case IN_START_TEST:
					{
						auto [Str, Read] = ReadStringFromCallArgs(VM, Info->CallInfo, 0);
						test NewTest {};
						if (Read == 0)
						{
							auto erri = VM->ErrorInfo.Peek();
							LogCompilerError("Error %s(%d): Couldn't read name for test!", erri->FileName, erri->Range.StartLine);
							Str = STR_LIT("Error Unknwon Test");
						}
						NewTest.StartTest(Str);
						VM->TestInstances.Push(NewTest);
					} break;
					case IN_END_TEST:
					{
						if (VM->TestInstances.IsEmpty())
						{
							auto erri = VM->ErrorInfo.Peek();
							LogCompilerError("Error %s(%d): end_test() found without accompanying start_test()!", erri->FileName, erri->Range.StartLine);
							break;
						}
						auto Test = VM->TestInstances.Pop();
						Test.EndTest();
					} break;
					case IN_CHECK_EQ:
					{
						if(VM->TestInstances.IsEmpty())
						{
							auto erri = VM->ErrorInfo.Peek();
							LogCompilerError("Error %s(%d): check_eq() found without accompanying start_test()!", erri->FileName, erri->Range.StartLine);
							break;
						}
						if(Info->CallInfo->Args.Count != 2)
						{
							auto erri = VM->ErrorInfo.Peek();
							LogCompilerError("Error %s(%d): check_eq() has invalid arguments!", erri->FileName, erri->Range.StartLine);
							break;
						}
						auto Test = VM->TestInstances.Pop();
						value *A = VM->Registers.GetValue(Info->CallInfo->Args[0]);
						value *B = VM->Registers.GetValue(Info->CallInfo->Args[1]);
						Test.CheckEq(A, B);
						VM->TestInstances.Push(Test);
					} break;
					case IN_ASSERT_EQ:
					{
						if(VM->TestInstances.IsEmpty())
						{
							auto erri = VM->ErrorInfo.Peek();
							LogCompilerError("Error %s(%d): check_eq() found without accompanying start_test()!", erri->FileName, erri->Range.StartLine);
							break;
						}
						if(Info->CallInfo->Args.Count != 2)
						{
							auto erri = VM->ErrorInfo.Peek();
							LogCompilerError("Error %s(%d): check_eq() has invalid arguments!", erri->FileName, erri->Range.StartLine);
							break;
						}

						auto Test = VM->TestInstances.Pop();
						value *A = VM->Registers.GetValue(Info->CallInfo->Args[0]);
						value *B = VM->Registers.GetValue(Info->CallInfo->Args[1]);
						auto r = Test.CheckEq(A, B);
						VM->TestInstances.Push(Test);

						if (r != TestCheck_Ok)
						{
							// @Note: Skip until the end of test - Vasko 09/10/2026
							int depth = 1;
							for (; depth > 0 && InstrIdx < VM->Executing->Code.Count; ++InstrIdx)
							{
								auto I = VM->Executing->Code[InstrIdx];
								if (I.Op == OP_INTRIN)
								{
									intrin_info *Info = (intrin_info *)I.Ptr;
									if (Info->Intrin == IN_START_TEST) depth++;
									if (Info->Intrin == IN_END_TEST) depth--;
								}
							}
							if (depth == 0)
								InstrIdx--;
						}
					} break;
					case IN_ADD_BUILD_TARGET:
					{
						compile_info BuildInfo = {};
						auto [Str, Read] = ReadStringFromCallArgs(VM, Info->CallInfo, 0);
						if (Read == 0)
						{
							LogCompilerError("Error: Couldn't read name for compilation target!");
							break;
						}

						value *s = VM->Registers.GetValue(Info->CallInfo->Args[Read]);
						memcpy(&BuildInfo, s->ptr, sizeof(compile_info));
						g_CompileTargets.Push({Str, BuildInfo});
					} break;
					case IN_VA_START:
					case IN_VA_END:
					{
						LogCompilerError("Interpreter encountered va_(start/end), the intrinsic cannot be executed!");
					} break;
					case IN_LEN:
					{
						value *s = VM->Registers.GetValue(Info->CallInfo->Args[0]);

						const type *T = GetType(I.Type);
						Assert(T->Kind == TypeKind_Function);
						Assert(T->Function.Returns.Count == 1);
						Assert(T->Function.ArgCount == 1);
						value V = {};
						V.Type = T->Function.Returns[0];
						u32 ArgTi = s->Type;
						const type *ArgT = GetType(ArgTi);
						if(ArgT->Kind == TypeKind_Pointer)
						{
							ArgTi = ArgT->Pointer.Pointed;
							ArgT = GetType(ArgTi);
						}
						switch(ArgT->Kind)
						{
							case TypeKind_Array:
							{
								WriteInt(&V, ArgT->Array.MemberCount);
							} break;
							case TypeKind_Slice:
							{
								u32 _;
								WriteInt(&V, *(size_t *)IndexVM(VM, s, 0, ArgTi, &_));
							} break;
							case TypeKind_Basic:
							{
								Assert(IsString(ArgT));
								u32 _;
								WriteInt(&V, *(size_t *)IndexVM(VM, s, 0, ArgTi, &_));
							} break;
							default: unreachable;
						}

						VM->Registers.AddValue(I.Result, V);
					} break;
					case IN_NO_COMPILE_OUTPUT:
					{
						g_StopCompileOutput = true;
					} break;
					case IN_RAISE_ERROR:
					{
						call_info *ci = Info->CallInfo;
						Assert(ci->Args.Count == 2);
						value *Fmt = VM->Registers.GetValue(ci->Args[0]);
						value *Location = VM->Registers.GetValue(ci->Args[1]);
						//string;
						DoCompileTimeRaiseError(VM, Fmt, Location);
					} break;
					case IN_GET_BUILD_ARGS:
					{
						const type *Type = GetType(I.Type);
						if(Type->Kind == TypeKind_Pointer)
							Type = GetType(Type->Pointer.Pointed);

						value *V = VM->Registers.GetValue(Info->CallInfo->Args[0]);
						u32 o;
						auto Count = (size_t *)IndexVM(VM, V, 0, Type->Function.Returns[0], &o);
						auto Data = *(interp_string **)IndexVM(VM, V, 1, Type->Function.Returns[0], &o);
						*Count = BuildScriptArgs.Count;
						for(size_t i = 0; i < BuildScriptArgs.Count; ++i)
						{
							Data[i] = StringToInterp(&BuildScriptArgs.Data[i]);
						}
					} break;
					case IN_DEBUG_BREAK:
					{
						VM->PerformingDebugAction = DebugAction_break;
					} break;
					case IN_ATOMIC_ADD:
					{
					} break;
					case IN_ATOMIC_LOAD:
					{
					} break;
					case IN_FENCE:
					{
					} break;
					case IN_CMPXCHG:
					{
					} break;
				}
			} break;
			case OP_INSERT:
			{
				const type *T = GetType(I.Type);
				Assert(T->Kind == TypeKind_Vector);
				if(I.Ptr)
				{
					ir_insert *Ins = (ir_insert *)I.Ptr;
					value *Val = VM->Registers.GetValue(Ins->ValueRegister);
					value *Vec = VM->Registers.GetValue(Ins->Register);
					const type *VT = GetType(Val->Type);
					value R = {};
					R.Type = I.Type;
					switch(T->Vector.Kind)
					{
						case Vector_Int:
						{
							Assert(HasBasicFlag(VT, BasicFlag_Integer) && VT->Basic.Kind == Basic_i32);
							IVEC4 v = {.v = Vec->ivec};
							v.e[Ins->Idx] = Val->i32;
							R.ivec = v.v;
						} break;
						case Vector_Float:
						{
							Assert(HasBasicFlag(VT, BasicFlag_Float) && VT->Basic.Kind == Basic_f32);
							VEC4 v = {.v = Vec->fvec};
							v.e[Ins->Idx] = Val->f32;
							R.fvec = v.v;
						} break;
					}
					VM->Registers.AddValue(I.Result, R);
				}
				else
				{
					value V = {};
					V.Type = I.Type;
					VM->Registers.AddValue(I.Result, V);
				}
			} break;
			case OP_EXTRACT:
			{
				const type *T = GetType(I.Type);
				Assert(T->Kind == TypeKind_Vector);
				value *Vec = VM->Registers.GetValue(I.Left);
				value R = {};
				switch(T->Vector.Kind)
				{
					case Vector_Int:
					{
						IVEC4 v = {.v = Vec->ivec};
						R.Type = Basic_i32;
						R.i32 = v.e[I.Right];
					} break;
					case Vector_Float:
					{
						VEC4 v = {.v = Vec->fvec};
						R.Type = Basic_f32;
						R.f32 = v.e[I.Right];
					} break;
				}
				VM->Registers.AddValue(I.Result, R);
			} break;
			case OP_GLOBAL:
			{
				// 	%0 = OP_INDEX  arr
				// 	%1 = OP_GLOBAL fn_foo
				// 	%0 = OP_STORE  %1
				const symbol *s = (const symbol *)I.Ptr;

				value *v = VM->Globals.GetValue(s->Register);
				if(((v->Flags & value_flag::Global) == 0) || v->ptr == NULL)
				{
					const error_info *e = s->Node->ErrorInfo;
					if(!VM->ErrorInfo.IsEmpty() && VM->ErrorInfo.Peek() != NULL)
						e = VM->ErrorInfo.Peek();

					if(!g_DontErrorForMissingGlobals)
					{
						RaiseError(false, *e, "Global value %s is not available to interpreter", s->LinkName->Data);
					}
					return { INTERPRET_RUNTIME_ERROR };
				}
				Assert(v->Flags & value_flag::Global);
				value NewVal = *v;
				NewVal.Type = GetPointerTo(s->Type);
				Assert(NewVal.ptr);
				VM->Registers.AddValue(I.Result, NewVal);
				if(VM->KeepTrackOfStoredGlobals)
				{
					b32 Found = false;
					For(VM->Registers.Links)
					{
						if(it->LocalRegister == I.Result)
						{
							Found = true;
						}
					}
					if(!Found)
						VM->Registers.Links.Push(global_link{.GlobalRegister = s->Register, .LocalRegister = I.Result});
				}
			} break;
			case OP_ZEROUT:
			{
				value *Value = VM->Registers.GetValue(I.Right);
				memset(Value->ptr, 0, GetTypeSize(I.Type));
			} break;
			case OP_PTRDIFF:
			{
				auto LHS = VM->Registers.GetValue(I.Left);
				auto RHS = VM->Registers.GetValue(I.Right);
				const type *T = GetType(I.Type);
				Assert(T->Kind == TypeKind_Pointer);
				value Value = {};
				Value.Type = I.Type;
				Value.ptr = (void *)(((u8 *)LHS->ptr - (u8 *)RHS->ptr) / GetTypeSize(T->Pointer.Pointed));
				VM->Registers.AddValue(I.Result, Value);
			} break;
			case OP_CONSTINT:
			{
				const type *T = GetType(I.Type);
				u64 Val = I.BigRegister;
				value Value = {};
				Value.Type = I.Type;
				IntForT(T, Val, &Value);
				VM->Registers.AddValue(I.Result, Value);
			} break;
			case OP_NULL:
			{
				value Value = {};
				Value.Type = I.Type;
				VM->Registers.AddValue(I.Result, Value);
			} break;
			case OP_ENUM_ACCESS:
			const_value V;
			{
				const type *T = GetType(I.Type);
				Assert(T->Kind == TypeKind_Enum);
				V = T->Enum.Members[I.Right].Value;
				if(T->Enum.Members[I.Right].Evaluate.IsValid())
				{
					LDEBUG("UNRESOLVED ENUM!");
					return { INTERPRET_RUNTIME_ERROR };
				}
				I.Op = OP_CONST;
				I.BigRegister = (u64)&V;
			}
			// fallthrough
			case OP_CONST:
			{
				b32 NoAdd = false;
				value VMValue = {};
				VMValue.Type = I.Type;
				const_value *Val = (const_value *)I.BigRegister;
				const type *Type = GetType(I.Type);
				if(Type->Kind == TypeKind_Enum)
					Type = GetType(Type->Enum.Type);

				if(Type->Kind == TypeKind_Basic)
				{
					if(Type->Basic.Flags & BasicFlag_Float)
					{
						switch(Type->Basic.Kind)
						{
							case Basic_f64:
							{
								switch(Val->Type)
								{
									case const_type::Integer:
									{
										VMValue.f64 = Val->Int.Signed;
									} break;
									case const_type::Float:
									{
										VMValue.f64 = Val->Float;
									} break;
									default: unreachable;
								}
							} break;
							case Basic_f32:
							{
								switch(Val->Type)
								{
									case const_type::Integer:
									{
										VMValue.f32 = Val->Int.Signed;
									} break;
									case const_type::Float:
									{
										VMValue.f32 = Val->Float;
									} break;
									default: unreachable;
								}
							} break;
							default: unreachable;
						}
					}
					else if(Type->Basic.Flags & BasicFlag_Integer)
					{
						switch(Val->Type)
						{
							case const_type::Integer:
							{
								if(Val->Int.IsSigned)
								{
									IntForT(Type, Val->Int.Signed, &VMValue);
								}
								else
								{
									IntForT(Type, Val->Int.Unsigned, &VMValue);
								}
							} break;
							case const_type::Float:
							{
								if(Val->Int.IsSigned)
									VMValue.i64 = Val->Float;
								else
									VMValue.u64 = Val->Float;
							} break;
							default: unreachable;
						}
					}
					else if(Type->Basic.Flags & BasicFlag_String)
					{
						NoAdd = true;
						//@Note: Should be done before running the function
						//void *Memory = VM->Stack.Peek().Allocate(sizeof(size_t)*2);

						//*(size_t *)Memory = GetUTF8Count(Val->String.Data);

						//void *StringData = InterpreterAllocateString(VM, Val->String.Data);
						//void **MemoryLocation = (void **)Memory + 1;
						//*MemoryLocation = StringData;

						//VMValue.ptr = Memory;
					}
					else if(Type->Basic.Flags & BasicFlag_Boolean)
					{
						if(Val->Type == const_type::Integer)
						{
							VMValue.u64 = Val->Int.Unsigned ? 1 : 0;
						}
						else
						{
							Assert(Val->Type == const_type::Float);
							VMValue.u64 = Val->Float ? 1 : 0;
						}
					}
					else if(HasBasicFlag(Type, BasicFlag_TypeID))
					{

						if(Val->Type == const_type::Integer)
						{
							VMValue.i64 = Val->Int.Signed;
						}
						else
						{
							Assert(Val->Type == const_type::Float);
							VMValue.f64 = Val->Float;
						}
					}
					else
					{
						LDEBUG("%s", GetTypeName(Type));
						unreachable;
					}
				}
				else if(Type->Kind == TypeKind_Pointer)
				{
					if(IsCString(Type))
					{
						switch(Val->Type)
						{
							case const_type::Integer:
							{
								if(Val->Int.IsSigned)
									VMValue.ptr = (void *)Val->Int.Signed;
								else
									VMValue.ptr = (void *)Val->Int.Unsigned;
							} break;
							case const_type::Vector:
							case const_type::Aggr:
							case const_type::Float:
							{
								unreachable;
							} break;
							case const_type::String:
							{
								LastValIsCString = true;
								LastCStringLocation = I.Result;
								NoAdd = true;
								// @Note: Done before execution
								// VMValue.ptr = InterpreterAllocateString(VM, Val->String.Data);
							} break;
						}
					}
					else
						VMValue.ptr = (void *)Val->Int.Unsigned;
				}
				else
				{
					Assert(Val->Type == const_type::Aggr);
					VMValue.ptr = Val->Struct.Ptr;
				}

				if(!NoAdd)
					VM->Registers.AddValue(I.Result, VMValue);
			} break;
			case OP_UNREACHABLE:
			{
				if(I.Right != true)
				{
					LERROR("REACHED UNREACHABLE STATEMENT IN INTERPRETER!!!");
					unreachable;
				}
			} break;
			case OP_FN:
			{
				function *Fn = (function *)I.Ptr;
				value V = {};
				V.Type = Fn->Type;
				V.ptr = TagFnPointer(Fn);
				VM->Registers.AddValue(I.Result, V);
			} break;
			case OP_RUN:
			{
				basic_block *Found = NULL;
				For(OptionalBlocks)
				{
					if(it->ID == I.Right)
					{
						Found = it;
					}
				}
				if(Found == NULL)
				{
					RaiseError(false, *VM->ErrorInfo.Peek(), "Invalid context for #run");
					return { INTERPRET_RUNTIME_ERROR };
				}

				auto WasExec = VM->Executing;
				//VM->Executing->Code = SliceFromArray(Found->Code);
				code_chunk Chunk;
				Chunk.Code = SliceFromArray(Found->Code);
				VM->Executing = &Chunk;

				interpret_result Result = Run(VM, OptionalBlocks, OptionalArgs);

				VM->Executing = WasExec;
				if(Result.Kind == INTERPRET_RUNTIME_ERROR)
					return Result;

				// @Note: not sure about this one, if #run found a return maybe just return out of the function? idk
				if(Result.Kind == INTERPRET_OK)
					return Result;

				VM->Registers.AddValue(I.Result, Result.Result);
			} break;
			case OP_ALLOC:
			{
				// @Note: Done before execution
				//const type *Type = GetType(I.Type);
				//uint Size = GetTypeSize(Type);
				//value Value = {};
				//Value.Type = GetPointerTo(I.Type);
				//Value.ptr = VM->Stack.Peek().Allocate(Size);
				//VM->Registers.AddValue(I.Result, Value);
			} break;
			case OP_LOAD:
			{
				b32 NoResult = false;
				value *Value = VM->Registers.GetValue(I.Right);
				value Result = Load(VM, Value, I.Type, &NoResult, I.Result);

				if(!NoResult)
					VM->Registers.AddValue(I.Result, Result);
			} break;
			case OP_TYPEINFO:
			{
				value *TypeTable = VM->Globals.GetValue(I.Left);
				value *Idx = VM->Registers.GetValue(I.Right);
				void *Data = *(((void **)TypeTable->ptr) + 1);
				u8 *Result = ((u8 *)Data) + Idx->i64 * GetTypeSize(I.Type);
				value V = {};
				V.Type = GetPointerTo(I.Type);
				V.ptr = Result;
				VM->Registers.AddValue(I.Result, V);
			} break;
			case OP_SWITCHINT:
			{
				ir_switchint *Info = (ir_switchint *)I.Ptr;
				value *Matcher = VM->Registers.GetValue(Info->Matcher);
				bool Found = false;
				ForArray(Idx, Info->Cases)
				{
					u32 Case = Info->Cases[Idx];
					value *Value = VM->Registers.GetValue(Info->OnValues[Idx]);
					if(Idx != Info->Default && Matcher->u64 == Value->u64)
					{
						if(!OptionalBlocks.IsValid())
							return { INTERPRET_RUNTIME_ERROR };

						Found = true;
						VM->Executing->Code = SliceFromArray(FindBlockByID(OptionalBlocks, Case).Code);
					}
				}
				if(!Found)
				{
					if(Info->Default != -1)
					{
						u32 ID = Info->Cases[Info->Default];
						VM->Executing->Code = SliceFromArray(FindBlockByID(OptionalBlocks, ID).Code);
					}
					else
					{
						VM->Executing->Code = SliceFromArray(FindBlockByID(OptionalBlocks, Info->After).Code);
					}
				}

				InstrIdx = -1;
			} break;
			case OP_STORE:
			{
				value *Left = VM->Registers.GetValue(I.Left);
				value *Right = VM->Registers.GetValue(I.Right);
				Store(VM, Left, Right, I.Type);
				if(VM->KeepTrackOfStoredGlobals && Right->Flags & value_flag::Global)
				{
					u32 GlobalRegister = -1;
					For(VM->Registers.Links)
					{
						if(it->LocalRegister == I.Right)
						{
							GlobalRegister = it->GlobalRegister;
						}
					}
					// @TODO: Investigate if this should be an if or an assert
					if(GlobalRegister != -1)
					{
						VM->StoredGlobals[Left->ptr] = GlobalRegister;
					}
				}
				VM->Registers.LastAdded = I.Result;
			} break;
			case OP_INDEX:
			{
				value Result = {};
				value *Operand = VM->Registers.GetValue(I.Left);
				Result.ptr = IndexVM(VM, Operand, I.Right, I.Type, &Result.Type);
				Result.Type = GetPointerTo(Result.Type);
				VM->Registers.AddValue(I.Result, Result);
			} break;
			case OP_RET:
			{
				if(I.Left == -1)
				{
					return { INTERPRET_OK, {} };
				}
				else
				{
					if(VM->IsCurrentFnRetInPtr)
					{
						value *RetPtr = &OptionalArgs.Data[0];
						value *RetVal = VM->Registers.GetValue(I.Left);
						Store(VM, RetPtr, RetVal, I.Type);
						return { INTERPRET_OK, *RetPtr, (u8)(LastValIsCString ? ResultFlag_IsString : 0) };
					}
					else
					{
						return { INTERPRET_OK, *VM->Registers.GetValue(I.Left), (u8)(LastValIsCString ? ResultFlag_IsString : 0) };
					}
				}
			} break;
			case OP_PTRCAST:
			{
				value Result = {};
				Result.Type = I.Type;
				Result.ptr = VM->Registers.GetValue(I.Right)->ptr;
				VM->Registers.AddValue(I.Result, Result);
			} break;
			case OP_BITCAST:
			{
				u32 ToType = I.Type;
				value *Val_ = VM->Registers.GetValue(I.Right);
				value FixType = *Val_;
				FixType.Type = I.Left;

				const type *From = GetType(I.Left);
				if(IsBitCastPreAllocated(GetType(ToType)))
				{
					value *PreAlloc = VM->Registers.GetValue(I.Result);
					PerformCast(&FixType, From, ToType, true, PreAlloc->ptr);
				}
				else
				{
					value Result = PerformCast(&FixType, From, ToType, true, NULL);
					VM->Registers.AddValue(I.Result, Result);
				}
			} break;
			case OP_MEMCPY:
			{
				value *Dst = VM->Registers.GetValue(I.Left);
				value *Src = VM->Registers.GetValue(I.Right);
				memcpy(Dst->ptr, Src->ptr, GetTypeSize(I.Type));
			} break;
			case OP_CAST:
			{
				u32 ToType = I.Type;
				value *Val_ = VM->Registers.GetValue(I.Left);
				value FixType = *Val_;
				FixType.Type = I.Right;

				const type *From = GetType(I.Right);
				value Result = PerformCast(&FixType, From, ToType, false);
				VM->Registers.AddValue(I.Result, Result);
			} break;
			case OP_CALL:
			{
				call_info *CallInfo = (call_info *)I.BigRegister;
				value *Operand = VM->Registers.GetValue(CallInfo->Operand);
				if(Operand->ptr == NULL)
				{
					RaiseError(false, *VM->ErrorInfo.Peek(), "Compile time interpreter cannot find called function. If it's in a dynamic library, you can load dynamic libraries for compile time execution using the #load_dl and #load_system_dl directives.");
					return { INTERPRET_RUNTIME_ERROR };
				}

				if(!IsPointerTagged(Operand->ptr))
				{
					value Result = PerformForeignFunctionCall(VM, CallInfo, Operand);
					if(I.Type == Basic_error)
					{
							return { INTERPRET_RUNTIME_ERROR };
					}
					else if(I.Type != INVALID_TYPE)
					{
#if 0
						const type *T = GetType(I.Type);
						@NOTE: Some people use ~0 to denote an error pointer, so this is not a valid check

						if(IsFnOrPtr(T) && IsPointerTagged(Result.ptr))
						{
							RaiseError(false, *VM->ErrorInfo.Peek(), "The returned function pointer has its upper bits set, making it appear tagged to the interpreter. This is invalid.");
							return { INTERPRET_RUNTIME_ERROR };
						}
#endif
						VM->Registers.AddValue(I.Result, Result);
					}
				}
				else
				{
					dynamic<value> Args = {};
					ForArray(Idx, CallInfo->Args)
					{
						Args.Push(*VM->Registers.GetValue(CallInfo->Args[Idx]));
					}
					interpret_result Result = PerformNativeFunctionCall(VM, Operand->ptr, I.Result, SliceFromArray(Args));
					
					Args.Free();
					if(Result.Kind == INTERPRET_RUNTIME_ERROR)
						return Result;

					if(Result.Flags & ResultFlag_IsString)
					{
						LastValIsCString = true;
						LastCStringLocation = I.Result;
					}
				}
			} break;
			case OP_ALLOCGLOBAL:
			{
				// @Note: Done before execution
				//int Size = GetTypeSize(I.Type);
				//value Result = {};
				//Result.ptr = ArenaAllocate(&VM->Arena, Size * I.BigRegister);
				//Result.Type = GetArrayType(I.Type, I.BigRegister);
				//VM->Registers.AddValue(I.Result, Result);
			} break;
			case OP_ARG:
			{
				if(!OptionalArgs.IsValid() || VM->CurrentFn.Name == NULL)
				{
					Assert(false);
					return { INTERPRET_RUNTIME_ERROR };
				}
				int Index = I.BigRegister;
				arg_location Loc;
				if(Index < VM->CurrentFn.Args.Count)
				{
					Loc = VM->CurrentFn.Args[Index];
				}
				else
				{
					arg_location Last = VM->CurrentFn.Args[VM->CurrentFn.Args.Count - 1];
					Loc = arg_location{.Load = LoadAs_Normal, .Start = Last.Start + Last.Count, .Count = 1};
				}

				switch(Loc.Load)
				{
					case LoadAs_Normal:
					{
						Assert(Loc.Count == 1);
						VM->Registers.AddValue(I.Result, OptionalArgs[Loc.Start]);
					} break;
					case LoadAs_Int:
					{
						Assert(Loc.Count == 1);
						Assert(GetType(I.Type)->Kind == TypeKind_Struct);
						int TypeSize = GetTypeSize(I.Type);
						void *Memory = VM->Stack.Peek().Allocate(TypeSize);
						value Value = {};
						Value.Type = I.Type;
						Value.ptr = Memory;

						auto Arg = OptionalArgs[Loc.Start];
						const type *ArgT = GetType(Arg.Type);
						switch(TypeSize)
						{
							case 1:
							{
								if(IsSigned(ArgT))
								{
									memcpy(Memory, &Arg.i8, 1);
								}
								else
								{
									memcpy(Memory, &Arg.u8, 1);
								}
							} break;
							case 2:
							{
								if(IsSigned(ArgT))
								{
									memcpy(Memory, &Arg.i16, 2);
								}
								else
								{
									memcpy(Memory, &Arg.u16, 2);
								}
							} break;
							case 4:
							{
								if(IsSigned(ArgT))
								{
									memcpy(Memory, &Arg.i32, 4);
								}
								else
								{
									memcpy(Memory, &Arg.u32, 4);
								}
							} break;
							case 8:
							{
								if(IsSigned(ArgT))
								{
									memcpy(Memory, &Arg.i64, 8);
								}
								else
								{
									memcpy(Memory, &Arg.u64, 8);
								}
							} break;
							default: unreachable;
						}
						VM->Registers.AddValue(I.Result, Value);
					} break;
					case LoadAs_MultiInt:
					{
						Assert(Loc.Count == 2);
						Assert(GetType(I.Type)->Kind == TypeKind_Struct);
						int TypeSize = GetTypeSize(I.Type);
						u8 *Memory = (u8 *)VM->Stack.Peek().Allocate(TypeSize);
						value Int1 = OptionalArgs[Loc.Start];
						value Int2 = OptionalArgs[Loc.Start+1];
						memcpy(Memory, &Int1.u64, 8);
						switch(TypeSize-8)
						{
							case 8:
							{
								memcpy(Memory+8, &Int2.u64, 8);
							} break;
							case 4:
							{
								memcpy(Memory+8, &Int2.u64, 4);
							} break;
							case 2:
							{
								memcpy(Memory+8, &Int2.u64, 2);
							} break;
							default :unreachable;
						}

						value Value = {};
						Value.Type = I.Type;
						Value.ptr = Memory;
						VM->Registers.AddValue(I.Result, Value);
					} break;
					case LoadAs_Floats:
					{
						const type *T = GetType(I.Type);
						Assert(T->Kind == TypeKind_Struct);
						int TypeSize = GetTypeSize(I.Type);
						void *Memory = VM->Stack.Peek().Allocate(TypeSize);
						u8 *Ptr = (u8 *)Memory;

						int At = Loc.Start;
						int i = 0;
						for(; i+1 < T->Struct.Members.Count; ++i)
						{
							value V = OptionalArgs[At];
							u32 First = T->Struct.Members[i].Type;
							u32 Second = T->Struct.Members[i + 1].Type;
							if(First == Basic_f32 && Second == Basic_f32)
							{
								int Size = GetTypeSize(Basic_f32) * 2;
								_mm_store_ps((float *)Ptr, V.fvec);
								++i;
								Ptr += Size;
							}
							else
							{
								if(First == Basic_f32)
								{
									memcpy(Ptr, &V.f32, 4);
									Ptr += 4;
								}
								else
								{
									memcpy(Ptr, &V.f64, 8);
									Ptr += 8;
								}
							}
							++At;
						}
						value Value = {};
						Value.Type = I.Type;
						Value.ptr = Memory;
						VM->Registers.AddValue(I.Result, Value);
					} break;
				}
			} break;
			case OP_IF:
			{
				if(!OptionalBlocks.IsValid())
				{
					Assert(false);
					return { INTERPRET_RUNTIME_ERROR };
				}

				value *Cond = VM->Registers.GetValue(I.Result);
				if(Cond->u8)
					VM->Executing->Code = SliceFromArray(FindBlockByID(OptionalBlocks, I.Left).Code);
				else
					VM->Executing->Code = SliceFromArray(FindBlockByID(OptionalBlocks, I.Right).Code);
				InstrIdx = -1;
			} break;
			case OP_JMP:
			{
				if(!OptionalBlocks.IsValid())
				{
					Assert(false);
					return { INTERPRET_RUNTIME_ERROR };
				}

				VM->Executing->Code = SliceFromArray(FindBlockByID(OptionalBlocks, I.BigRegister).Code);
				InstrIdx = -1;
			} break;
			case OP_ARRAYLIST:
			{
				array_list_info *Info = (array_list_info *)I.BigRegister;
				for(int Idx = 0; Idx < Info->Count; ++Idx)
				{
					value *Member = VM->Registers.GetValue(Info->Registers[Idx]);
					
					u32 OutType;
					value *Operand = VM->Registers.GetValue(Info->Alloc);
					void *MemberLocation = IndexVM(VM, Operand, Idx, I.Type, &OutType, true);
					value Ptr = {};
					Ptr.ptr = MemberLocation;
					Store(VM, &Ptr, Member, OutType);
				}
			} break;
			case OP_BITNOT:
			{
				value *V = VM->Registers.GetValue(I.Right);
				value R = {};
				R.Type = I.Type;
				const type *T = GetType(I.Type);
				Assert(T->Kind == TypeKind_Basic && T->Basic.Flags & BasicFlag_Integer);
				switch(T->Basic.Kind)
				{
					case Basic_u8:
					{
						R.u8 = ~V->u8;
					} break;
					case Basic_u16:
					{
						R.u16 = ~V->u16;
					} break;
					case Basic_u32:
					{
						R.u32 = ~V->u32;
					} break;
					case Basic_uint:
					case Basic_u64:
					{
						R.u64 = ~V->u64;
					} break;
					case Basic_i8:
					{
						R.i8 = ~V->i8;
					} break;
					case Basic_i16:
					{
						R.i16 = ~V->i16;
					} break;
					case Basic_i32:
					{
						R.i32 = ~V->i32;
					} break;
					case Basic_int:
					case Basic_i64:
					{
						R.i64 = ~V->i64;
					} break;
					default: unreachable;
				}
				VM->Registers.AddValue(I.Result, R);
			} break;
			case OP_ADD:
			{
				DoOp(VM, I, '+');
			} break;
			case OP_SUB:
			{
				DoOp(VM, I, '-');
			} break;
			case OP_MUL:
			{
				DoOp(VM, I, '*');
			} break;
			case OP_DIV:
			{
				DoOp(VM, I, '/');
			} break;
			case OP_MOD:
			{
				DoOp(VM, I, '%');
			} break;
			case OP_MEMCMP:
			{
				ir_memcmp *Info = (ir_memcmp *)I.Ptr;
				value *p1 = VM->Registers.GetValue(Info->LeftPtr);
				value *p2 = VM->Registers.GetValue(Info->RightPtr);
				value *count = VM->Registers.GetValue(Info->Count);
				value Result = {};
				Result.Type = Basic_bool;
				Result.u64 = memcmp(p1->ptr, p2->ptr, count->i64) == 0;
				VM->Registers.AddValue(I.Result, Result);
			} break;
			case OP_MEMSET:
			{
				value *p = VM->Registers.GetValue(I.Right);
				memset(p->ptr, 0, GetTypeSize(I.Type));
			} break;
			BIN_BIN_OP(AND, &);
			BIN_BIN_OP(OR, |);
			BIN_BIN_OP(XOR, ^);
			BIN_BIN_OP(SR, >>);
			BIN_BIN_OP(SL, <<);
			BIN_COMP_OP(GREAT, >);
			BIN_COMP_OP(LESS, <);
			BIN_COMP_OP(GEQ, >=);
			BIN_COMP_OP(LEQ, <=);
			BIN_COMP_OP(EQEQ,==);
			BIN_COMP_OP(NEQ, !=);
			case OP_DEBUGINFO:
			{
				ir_debug_info *Info = (ir_debug_info *)I.Ptr;
				if(Info->type == IR_DBG_ERROR_INFO)
				{
					VM->ErrorInfo.Peek() = Info->err_i.ErrorInfo;
				}
				else if(VM->PerformingDebugAction == DebugAction_break)
				{
					VM->PerformingDebugAction = DebugAction_step_instruction;
				}
				if(Info->type == IR_DBG_STEP_LOCATION && VM->PerformingDebugAction == DebugAction_next_stmt)
					VM->PerformingDebugAction = DebugAction_break;
			} break;
			case OP_RESULT:
			{
				if(LastCStringLocation == I.Right)
					LastValIsCString = true;
				VM->Registers.LastAdded = I.Right;
			}
			break;
			default:
			{
				LERROR("-- COMPILER BUG --\nUnsupported Interpreter OP: (%d/%d)", I.Op, OP_COUNT-1);
				return { INTERPRET_RUNTIME_ERROR };
			} break;
		}
	}
	value Result = *VM->Registers.GetValue(VM->Registers.LastAdded);
	if(VM->KeepTrackOfStoredGlobals && Result.Flags & value_flag::Global)
	{
		u32 GlobalRegister = -1;
		For(VM->Registers.Links)
		{
			if(it->LocalRegister == VM->Registers.LastAdded)
			{
				GlobalRegister = it->GlobalRegister;
			}
		}
		// @TODO: Investigate if this should be an if or an assert
		if(GlobalRegister != -1)
		{
			VM->StoredGlobals[Result.ptr] = GlobalRegister;
		}
	}
	return { INTERPRET_NORETURN, Result, (u8)(LastValIsCString ? ResultFlag_IsString : 0) };
}

void MakeInterpreter(interpreter &VM, slice<module*> Modules, u32 MaxRegisters)
{
	ForArray(MIdx, Modules)
	{
		module *m = Modules[MIdx];
		ForArray(FIdx, m->Files)
		{
			file *f = m->Files[FIdx];
			ForArray(Idx, f->IR->Functions)
			{
				MaxRegisters = mmax(MaxRegisters, f->IR->Functions[Idx].LastRegister);
			}
		}
	}

	InitArenaMem(&VM.Arena, GB(64), MB(1));
	VM.Globals.Init(MaxRegisters, VM.StackAllocator.Push(MaxRegisters * sizeof(value)));
	memset(VM.Globals.Registers, 0, MaxRegisters * sizeof(value)); // @TODO: crash here randomly

	ForArray(MIdx, Modules)
	{
		module *m = Modules[MIdx];
		for(auto [_, s] : m->Globals)
		{
			value Value = {};
			Value.Type = s->Type;
			Value.Flags |= value_flag::Global;
			if(s->LinkName)
			{
				static const string GlobalInits = STR_LIT("base.global_initializers");
				//static const string Main = STR_LIT("main.main");
				if(*s->LinkName == GlobalInits/* || *s->LinkName == Main*/)
					continue;
			}

			const type *T = GetType(s->Type);
			if(T->Kind == TypeKind_Function)
			{
				if(s->Flags & SymbolFlag_Extern)
				{
					For(g_DLs)
					{
						void *Proc = GetSymLibrary(*it, s->LinkName->Data);
						if(Proc)
						{
							Value.ptr = Proc;
							break;
						}
					}

					if(Value.ptr == NULL)
					{
						//LERROR("Couldn't find external function %s in compiler linked DLLs.\n\t Referenced in module %s", s->LinkName->Data, m->Name.Data);
					}
				}
				else
				{
					Value.ptr = s->Node->Fn.IR;
					Value.ptr = (void *)((u64)Value.ptr | (1ull << MARK_BIT));
				}
				VM.Globals.AddValue(s->Register, Value);
			}
			else
			{
				//Value.ptr = ArenaAllocate(&VM.Arena, GetTypeSize(T));
			}
		}
	}

	VM.KeepTrackOfStoredGlobals = true;
	EvaluateEnums(&VM);

	g_DontErrorForMissingGlobals = true;
	size_t GlobalsFailedLast = 0;
	size_t GlobalsFailed = 0;
	do {
		GlobalsFailed = 0;
		ForArray(MIdx, Modules)
		{
			module *m = Modules[MIdx];
			ForArray(FIdx, m->Files)
			{
				file *f = m->Files[FIdx];
				GlobalsFailed += DoGlobals(&VM, f->IR);
			}
		}
		if(!g_DontErrorForMissingGlobals)
			break;
		if(GlobalsFailed == GlobalsFailedLast)
			g_DontErrorForMissingGlobals = false;
		GlobalsFailedLast = GlobalsFailed;
	} while(GlobalsFailed > 0);
	g_DontErrorForMissingGlobals = false;

	string TypeTableInitName = STR_LIT("base.__TypeTableInit");
	ForArray(MIdx, Modules)
	{
		module *m = Modules[MIdx];
		ForArray(FIdx, m->Files)
		{
			file *f = m->Files[FIdx];
			ForArray(fnIdx, f->IR->Functions)
			{
				function fn = f->IR->Functions[fnIdx];
				if(*fn.Name == TypeTableInitName)
				{
					auto Result = InterpretFunction(&VM, fn, {});
					Assert(Result.Kind == INTERPRET_OK);
				}
			}
		}
	}

	VM.KeepTrackOfStoredGlobals = false;
	ForArray(MIdx, Modules)
	{
		module *m = Modules[MIdx];
		ForArray(FIdx, m->Files)
		{
			file *f = m->Files[FIdx];
			DoRuns(&VM, f->IR);
		}
	}

}

interpret_result RunBlocks(interpreter *VM, function Fn, slice<basic_block> Blocks, slice<value>Args, slice<instruction> Start, b32 Globals = false)
{
	if(!VM->HasSetSigHandler)
	{
		VM->HasSetSigHandler = true;
		PlatformSetSignalHandler(InterpSegFault, VM);
	}

	function WasFn = VM->CurrentFn;
	VM->CurrentFn = Fn;
	void *StackMemory = VM->StackAllocator.Push(MB(1));
	void *RegisterMemory = VM->StackAllocator.Push(Fn.LastRegister * sizeof(value));
	VM->ErrorInfo.Push(NULL);

	binary_stack Stack = {};
	Stack.Memory = StackMemory;
	Stack.MaxMem = MB(1);
	VM->Stack.Push(Stack);

	code_chunk Chunk;
	Chunk.Code = Start;
	VM->Executing = &Chunk;

	VM->Registers.Init(Fn.LastRegister, RegisterMemory);

	DoAllocationForBlocks(VM, Blocks, Globals);
	interpret_result Result = Run(VM, Blocks, Args);

	VM->Registers.DeInit();

	VM->ErrorInfo.Pop();
	VM->StackAllocator.Pop();
	VM->StackAllocator.Pop();

	VM->Stack.Pop();
	VM->CurrentFn = WasFn;
	return Result;
}

interpret_result InterpretFunction(interpreter *VM, function Function, slice<value> Args)
{
	VM->FunctionStack.Push(&Function);

	string SaveCurrentFn = VM->CurrentFnName;

	if(g_InterpreterTrace && Function.Name)
	{
		VM->CurrentFnName = *Function.Name;
		LINFO("Interp calling function %s with args:", Function.LinkName->Data);
		ForArray(Idx, Args)
		{
			LINFO("\t[%d]%s", Idx, GetTypeName(Args[Idx].Type));
		}
	}

	b32 WasCurrentFnRetInPtr = VM->IsCurrentFnRetInPtr;

	auto Blocks = SliceFromArray(Function.Blocks);
	auto FindFirstBlock = [](slice<basic_block> Blocks) -> slice<instruction> {
		For(Blocks) {
			if(it->ID == 0)
				return SliceFromArray(it->Code);
		}
		unreachable;
	};

	VM->IsCurrentFnRetInPtr = Function.ReturnPassedInPtr;
	interpret_result Result = RunBlocks(VM, Function, Blocks, Args, FindFirstBlock(Blocks));

	VM->IsCurrentFnRetInPtr = WasCurrentFnRetInPtr;
	VM->CurrentFnName = SaveCurrentFn;

	VM->FunctionStack.Pop();
	return Result;
}

void EvaluateEnums(interpreter *VM)
{
	uint TC = GetTypeCount();

	binary_stack Stack = {};
	Stack.Memory = VM->StackAllocator.Push(MB(1));

	VM->Stack.Push(Stack);

	for(int i = 0; i < TC; ++i)
	{ 
		const type *T = GetType(i);
		if(T->Kind == TypeKind_Enum)
		{
			For(T->Enum.Members)
			{
				interpret_result Result = RunBlocks(VM, {}, {}, {}, it->Evaluate);
				if(Result.Kind == INTERPRET_RUNTIME_ERROR)
				{
					RaiseError(false, *it->Expr->ErrorInfo,
							"Couldn't evaluate enum expression at compile time.\n"
							"Make sure that you are not using other enums in the expression");
				}
				else
				{
					Assert((Result.Flags & ResultFlag_IsString) == 0);
					it->Value = FromInterp(Result.Result, false);
				}

				// @NOTE: this marks the enum as evaluated
				it->Evaluate = {};
			}
		}
	}

	VM->StackAllocator.Pop();
	VM->Stack.Pop();
}

value CopyGlobal(value *V)
{
	if (IsLoadableType(V->Type))
		return *V;

	const type *T = GetType(V->Type);
	if (T->Kind == TypeKind_Function)
		return *V;

	// @TODO: Is this enough
	// Vasko - 22/11/2026
	size_t Size = GetTypeSize(T, true);
	value R = *V;
	R.ptr = malloc(Size);
	memcpy(R.ptr, V->ptr, Size);
	return R;
}

size_t DoGlobals(interpreter *VM, ir *IR)
{
	size_t Failed = 0;
	For(IR->Globals)
	{
		if(it->Evaled)
			continue;

		if(it->Init.Name == NULL)
		{
			value Result = {};
			Result.Type = it->s->Type;
			Result.ptr = ArenaAllocate(&VM->Arena, GetTypeSize(it->s->Type));
			Result.Flags |= value_flag::Global;
			VM->Globals.AddValue(it->s->Register, Result);
			it->Evaled = true;
			continue;
		}

		auto se = it->s->Node->ErrorInfo;
		auto b = MakeBuilder();
		PushBuilderFormated(&b, "While evaluating initializer for global variable %s at %s(%d:%d)",
				it->s->Name->Data, se->FileName, se->Range.StartLine, se->Range.StartChar);
		SetBonusMessage(MakeString(b));

		slice<basic_block> blocks = SliceFromArray(it->Init.Blocks);
		basic_block FirstBlock = FindBlockByID(blocks, 0);
		interpret_result Result = RunBlocks(VM, it->Init, blocks, {}, SliceFromArray(FirstBlock.Code), true);

		SetBonusMessage(STR_LIT(""));
		if(Result.Kind == INTERPRET_RUNTIME_ERROR)
		{
			Failed++;
		}
		else
		{
			Result.Result.Type = it->s->Type;
			const_value ConstVal = FromInterp(Result.Result, Result.Flags & ResultFlag_IsString);
			it->Value = ConstVal;

			if(IsLoadableType(it->s->Type))
			{
				value Global = {};
				Global.Type = it->s->Type;
				Global.ptr = ArenaAllocate(&VM->Arena, GetTypeSize(Global.Type));
				Store(VM, &Global, &Result.Result, it->s->Type);
				Result.Result = Global;
			}
			else
			{
				Result.Result = CopyGlobal(&Result.Result);
			}

			Result.Result.Flags |= value_flag::Global;
			VM->Globals.AddValue(it->s->Register, Result.Result);
			it->Evaled = true;
		}
	}
	return Failed;
}

string StringFromInterp(interp_string S)
{
	// @TODO: Maybe null termninate it?
	return string { S.Data, S.Count };
}

void DoRuns(interpreter *VM, ir *IR)
{
	b32 DoAbort = false;

	For(IR->GlobalRuns)
	{
		slice<basic_block> blocks = SliceFromArray(it->Blocks);
		basic_block FirstBlock = FindBlockByID(blocks, 0);
		interpret_result Result = RunBlocks(VM, *it, blocks, {}, SliceFromArray(FirstBlock.Code));
		if(Result.Kind == INTERPRET_RUNTIME_ERROR)
		{
			DoAbort = true;
			continue;
		}
	}

	if(DoAbort)
	{
		exit(1);
	}

	ForArray(Idx, IR->Functions)
	{
		auto fn = IR->Functions[Idx];
		For(fn.Runs)
		{
			uint BlockIndex = -1;
			ForArray(BIdx, fn.Blocks)
			{
				if(fn.Blocks[BIdx].ID == it->BlockID)
				{
					BlockIndex = BIdx;
					break;
				}
			}
			Assert(BlockIndex != -1);
			instruction RunI = fn.Blocks[BlockIndex].Code[it->Index];
			uint RunBlockID = RunI.Right;
			uint RunIndex = -1;
			ForArray(BIdx, fn.Blocks)
			{
				if(fn.Blocks[BIdx].ID == RunBlockID)
				{
					RunIndex = BIdx;
					break;
				}
			}
			Assert(RunIndex != -1);
			interpret_result Result = RunBlocks(VM, fn, SliceFromArray(fn.Blocks), {}, SliceFromArray(fn.Blocks[RunIndex].Code));

			if(Result.Kind == INTERPRET_RUNTIME_ERROR)
			{
				DoAbort = true;
				continue;
			}
			if(RunI.Type != INVALID_TYPE && RunI.Type != Basic_error)
			{
				Result.Result.Type = RunI.Type;
				const_value ConstVal = FromInterp(Result.Result, (Result.Flags & ResultFlag_IsString) != 0);
				instruction NewI = {};
				NewI.Op = OP_CONST;
				NewI.Type = RunI.Type;
				NewI.BigRegister = (u64)DupeType(ConstVal, const_value);
				NewI.Result = RunI.Result;
				fn.Blocks[BlockIndex].Code.Data[it->Index] = NewI;
			}
		}
	}

	if(DoAbort)
	{
		exit(1);
	}
}

