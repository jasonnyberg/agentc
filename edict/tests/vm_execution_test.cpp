// This file is part of AgentC.
//
// AgentC is free software: you can redistribute it and/or modify
// it under the terms of the GNU Lesser General Public License as
// published by the Free Software Foundation, either version 3 of
// the License, or (at your option) any later version.
//
// AgentC is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
// GNU Lesser General Public License for more details.
//
// You should have received a copy of the GNU Lesser General Public
// License along with AgentC. If not, see <https://www.gnu.org/licenses/>.

#include <gtest/gtest.h>
#include "../edict_vm.h"
#include "../edict_types.h"
#include "../edict_types.h"
#include "../edict_compiler.h"

using namespace agentc::edict;

static std::string valueToString(const CPtr<agentc::ListreeValue>& v) {
    if (!v || !v->getData() || v->getLength() == 0) return "";
    if ((v->getFlags() & agentc::LtvFlags::Binary) != agentc::LtvFlags::None) return "";
    return std::string(static_cast<char*>(v->getData()), v->getLength());
}

static bool isNullValue(const CPtr<agentc::ListreeValue>& v) {
    return v && (v->getFlags() & agentc::LtvFlags::Null) != agentc::LtvFlags::None;
}

static int runCode(EdictVM& vm, const std::string& source) {
    EdictCompiler compiler;
    BytecodeBuffer code = compiler.compile(source);
    return vm.execute(code);
}

TEST(EdictVM, EvalTest) {
    EdictVM vm;
    BytecodeBuffer code;
    code.addOp(VMOP_RESET);
    code.addOp(VMOP_PUSHEXT);
    code.addValue(Value("1 2"));
    code.addOp(VMOP_EVAL);
    int res = vm.execute(code);
    EXPECT_FALSE(res & 0x02);
    EXPECT_EQ(vm.getStackSize(), 2);
}

TEST(EdictVM, AutoDerefAssignment) {
    EdictVM vm;
    int res = runCode(vm, "[hello]@x x");
    EXPECT_FALSE(res & 0x02);
    auto top = vm.getStackTop();
    EXPECT_EQ(valueToString(top), "hello");
}

TEST(EdictVM, AssignNewDottedLeafCreatesOnlyFinalField) {
    auto nested = agentc::createNullValue();
    auto root = agentc::createNullValue();
    agentc::addNamedItem(root, "nested", nested);
    EdictVM vm(root);
    int res = runCode(vm, "'value @nested.leaf");
    ASSERT_FALSE(res & VM_ERROR) << vm.getError();
    auto leaf = nested->find("leaf", false);
    ASSERT_TRUE(leaf);
    auto value = leaf->getValue(false, false);
    ASSERT_TRUE(value);
    EXPECT_EQ(valueToString(value), "value");
}

TEST(EdictVM, AssignNewDottedLeafReplacementAndMissingIntermediateFallback) {
    auto nested = agentc::createNullValue();
    auto root = agentc::createNullValue();
    agentc::addNamedItem(root, "nested", nested);
    EdictVM vm(root);
    int res = runCode(vm, "'first @nested.leaf");
    ASSERT_FALSE(res & VM_ERROR) << vm.getError();
    auto leaf = nested->find("leaf", false);
    ASSERT_TRUE(leaf);
    size_t leafValues = 0;
    leaf->forEachValue([&](CPtr<agentc::ListreeValue>&) { ++leafValues; });
    EXPECT_EQ(leafValues, 1u);

    res = runCode(vm, "'second @nested.leaf");
    ASSERT_FALSE(res & VM_ERROR) << vm.getError();
    EXPECT_EQ(valueToString(leaf->getValue(false, false)), "second");

    // A missing parent must retain Cursor's original create-path semantics.
    res = runCode(vm, "'created @missing.branch.leaf");
    ASSERT_FALSE(res & VM_ERROR) << vm.getError();
    auto missing = root->find("missing", false);
    ASSERT_TRUE(missing);
    auto parent = missing->getValue(false, false);
    ASSERT_TRUE(parent);
    auto branch = parent->find("branch", false);
    ASSERT_TRUE(branch);
    auto branchValue = branch->getValue(false, false);
    ASSERT_TRUE(branchValue);
    auto final = branchValue->find("leaf", false);
    ASSERT_TRUE(final);
    EXPECT_EQ(valueToString(final->getValue(false, false)), "created");
}

TEST(EdictVM, AssignDottedLeafOnReadOnlyParentDoesNotMutateIt) {
    auto nested = agentc::createNullValue();
    nested->setReadOnly(true);
    auto root = agentc::createNullValue();
    agentc::addNamedItem(root, "nested", nested);
    EdictVM vm(root);
    int res = runCode(vm, "'blocked @nested.leaf");
    ASSERT_FALSE(res & VM_ERROR) << vm.getError();
    EXPECT_FALSE(nested->find("leaf", false));
}

TEST(EdictVM, AdjacentLiteralRefMatchesSeparatedOperandSequence) {
    auto root = agentc::createNullValue();
    auto bound = agentc::createStringValue("found");
    agentc::addNamedItem(root, "name", bound);
    BytecodeBuffer adjacent;
    adjacent.addOp(VMOP_PUSHEXT);
    adjacent.addValue(Value("name"));
    adjacent.addOp(VMOP_REF);
    EdictVM fast(root);
    ASSERT_FALSE(fast.execute(adjacent) & VM_ERROR) << fast.getError();
    EXPECT_EQ(fast.getStackTop().getSlabId(), bound.getSlabId());

    BytecodeBuffer separated;
    separated.addOp(VMOP_PUSHEXT);
    separated.addValue(Value("name"));
    separated.addOp(VMOP_DUP);
    separated.addOp(VMOP_POP);
    separated.addOp(VMOP_REF);
    EdictVM ordinary(root);
    ASSERT_FALSE(ordinary.execute(separated) & VM_ERROR) << ordinary.getError();
    EXPECT_EQ(ordinary.getStackTop().getSlabId(), bound.getSlabId());
}

TEST(EdictVM, AdjacentLiteralAssignMatchesSeparatedAndMissingValue) {
    auto root = agentc::createNullValue();
    BytecodeBuffer adjacent;
    adjacent.addOp(VMOP_PUSHEXT);
    adjacent.addValue(Value("value"));
    adjacent.addOp(VMOP_PUSHEXT);
    adjacent.addValue(Value("dest"));
    adjacent.addOp(VMOP_ASSIGN);
    EdictVM fast(root);
    ASSERT_FALSE(fast.execute(adjacent) & VM_ERROR) << fast.getError();
    auto dest = root->find("dest", false);
    ASSERT_TRUE(dest);
    EXPECT_EQ(valueToString(dest->getValue(false, false)), "value");

    auto otherRoot = agentc::createNullValue();
    BytecodeBuffer separated;
    separated.addOp(VMOP_PUSHEXT);
    separated.addValue(Value("value"));
    separated.addOp(VMOP_PUSHEXT);
    separated.addValue(Value("dest"));
    separated.addOp(VMOP_DUP);
    separated.addOp(VMOP_POP);
    separated.addOp(VMOP_ASSIGN);
    EdictVM ordinary(otherRoot);
    ASSERT_FALSE(ordinary.execute(separated) & VM_ERROR) << ordinary.getError();
    auto otherDest = otherRoot->find("dest", false);
    ASSERT_TRUE(otherDest);
    EXPECT_EQ(valueToString(otherDest->getValue(false, false)), "value");

    BytecodeBuffer missingValue;
    missingValue.addOp(VMOP_PUSHEXT);
    missingValue.addValue(Value("empty"));
    missingValue.addOp(VMOP_ASSIGN);
    auto emptyRoot = agentc::createNullValue();
    EdictVM noValue(emptyRoot);
    ASSERT_FALSE(noValue.execute(missingValue) & VM_ERROR) << noValue.getError();
    EXPECT_FALSE(emptyRoot->find("empty", false));
}

TEST(EdictVM, LiteralForwardingPreservesStrictLaxRewriteAndDynamicKeyBehavior) {
    auto root = agentc::createNullValue();
    agentc::addNamedItem(root, "present", agentc::createStringValue("yes"));
    BytecodeBuffer strict;
    strict.addOp(VMOP_LOOKUP_STRICT_NULL);
    strict.addOp(VMOP_PUSHEXT);
    strict.addValue(Value("missing"));
    strict.addOp(VMOP_REF);
    EdictVM strictVm(root);
    ASSERT_FALSE(strictVm.execute(strict) & VM_ERROR) << strictVm.getError();
    EXPECT_TRUE(isNullValue(strictVm.getStackTop()));

    BytecodeBuffer lax;
    lax.addOp(VMOP_LOOKUP_LAX);
    lax.addOp(VMOP_PUSHEXT);
    lax.addValue(Value("missing"));
    lax.addOp(VMOP_REF);
    EdictVM laxVm(root);
    ASSERT_FALSE(laxVm.execute(lax) & VM_ERROR) << laxVm.getError();
    EXPECT_EQ(valueToString(laxVm.getStackTop()), "missing");

    agentc::addNamedItem(root, "key", agentc::createStringValue("present"));
    BytecodeBuffer dynamic;
    dynamic.addOp(VMOP_PUSHEXT);
    dynamic.addValue(Value("key"));
    dynamic.addOp(VMOP_REF);
    dynamic.addOp(VMOP_REF);
    EdictVM dynamicVm(root);
    ASSERT_FALSE(dynamicVm.execute(dynamic) & VM_ERROR) << dynamicVm.getError();
    EXPECT_EQ(valueToString(dynamicVm.getStackTop()), "yes");

    BytecodeBuffer rewrite;
    rewrite.addOp(VMOP_PUSHEXT);
    rewrite.addValue(Value("alias"));
    rewrite.addOp(VMOP_REF);
    EdictVM rewriteVm(root);
    rewriteVm.addRewriteRule({"alias"}, {"present"});
    ASSERT_FALSE(rewriteVm.execute(rewrite) & VM_ERROR) << rewriteVm.getError();
    EXPECT_EQ(valueToString(rewriteVm.getStackTop()), "yes");
}

TEST(EdictVM, LiteralForwardingHandlesEndMalformedAndYieldResumeBoundaries) {
    EdictVM endVm;
    BytecodeBuffer end;
    end.addOp(VMOP_PUSHEXT);
    end.addValue(Value("last"));
    ASSERT_FALSE(endVm.execute(end) & VM_ERROR) << endVm.getError();
    EXPECT_EQ(valueToString(endVm.getStackTop()), "last");

    BytecodeBuffer truncated;
    truncated.addOp(VMOP_PUSHEXT);
    truncated.getData().push_back(VMEXT_STRING);
    truncated.getData().insert(truncated.getData().end(), {3, 0, 0, 0, 'x'});
    truncated.addOp(VMOP_REF); // Falls inside the declared, truncated payload.
    EdictVM truncatedVm;
    ASSERT_FALSE(truncatedVm.execute(truncated) & VM_ERROR) << truncatedVm.getError();
    auto truncatedValue = truncatedVm.getStackTop();
    ASSERT_TRUE(truncatedValue);
    EXPECT_EQ(truncatedValue->getLength(), 3u);

    BytecodeBuffer malformed;
    malformed.addOp(VMOP_PUSHEXT);
    malformed.getData().push_back(0xff);
    malformed.addOp(VMOP_REF);
    EdictVM malformedVm;
    EXPECT_TRUE(malformedVm.execute(malformed) & VM_ERROR);

    BytecodeBuffer scanning;
    scanning.addOp(VMOP_PUSHEXT);
    scanning.addValue(Value("failure"));
    scanning.addOp(VMOP_FAIL);
    scanning.addOp(VMOP_THROW);
    scanning.addOp(VMOP_PUSHEXT);
    scanning.addValue(Value("skipped"));
    scanning.addOp(VMOP_REF);
    scanning.addOp(VMOP_CATCH);
    EdictVM scanVm;
    ASSERT_FALSE(scanVm.execute(scanning) & VM_ERROR) << scanVm.getError();
    EXPECT_FALSE(scanVm.getStackTop());

    BytecodeBuffer yielding;
    yielding.addOp(VMOP_PUSHEXT);
    yielding.addValue(Value("first"));
    yielding.addOp(VMOP_REF);
    yielding.addOp(VMOP_YIELD);
    yielding.addOp(VMOP_PUSHEXT);
    yielding.addValue(Value("after"));
    EdictVM yieldVm;
    ASSERT_TRUE(yieldVm.execute(yielding) & VM_YIELD);
    ASSERT_FALSE(yieldVm.resume() & VM_ERROR) << yieldVm.getError();
    EXPECT_EQ(valueToString(yieldVm.getStackTop()), "after");
}

TEST(EdictVM, YieldedExecutionCanResumeCurrentCodeFrame) {
    EdictVM vm;
    int res = runCode(vm, "'before yield! 'after");
    ASSERT_TRUE(res & VM_YIELD);
    EXPECT_FALSE(res & VM_COMPLETE);

    auto yieldedPhase = vm.getStackTop();
    EXPECT_EQ(valueToString(yieldedPhase), "before");

    res = vm.resume();
    EXPECT_FALSE(res & VM_YIELD);
    EXPECT_TRUE(res & VM_COMPLETE);
    EXPECT_EQ(valueToString(vm.getStackTop()), "after");
}

TEST(EdictVM, FrozenThunkUsesPrivateInstructionPointerAcrossResumeAndReuse) {
    EdictVM vm;
    EdictCompiler compiler;

    int res = vm.execute(compiler.compile("[ 'before yield! 'after ] freeze! @t t!"));
    ASSERT_TRUE(res & VM_YIELD) << vm.getError();
    EXPECT_EQ(valueToString(vm.getStackTop()), "before");

    res = vm.resume();
    ASSERT_FALSE(res & VM_YIELD) << vm.getError();
    ASSERT_TRUE(res & VM_COMPLETE) << vm.getError();
    EXPECT_EQ(valueToString(vm.getStackTop()), "after");

    res = vm.execute(compiler.compile("t!"));
    ASSERT_TRUE(res & VM_YIELD) << vm.getError();
    EXPECT_EQ(valueToString(vm.getStackTop()), "before");

    res = vm.resume();
    ASSERT_FALSE(res & VM_YIELD) << vm.getError();
    ASSERT_TRUE(res & VM_COMPLETE) << vm.getError();
    EXPECT_EQ(valueToString(vm.getStackTop()), "after");
}

TEST(EdictVM, NestedFrozenThunkReturnsToCallerContinuation) {
    EdictVM vm;
    EdictCompiler compiler;
    int res = vm.execute(compiler.compile("[ 'inside ] freeze! @t t! 'outside"));
    ASSERT_FALSE(res & VM_ERROR) << vm.getError();
    ASSERT_TRUE(res & VM_COMPLETE);
    EXPECT_EQ(valueToString(vm.getStackTop()), "outside");
}

TEST(EdictVM, UndefinedSymbolFallsBack) {
    EdictVM vm;
    int res = runCode(vm, "not_defined");
    EXPECT_FALSE(res & 0x02);
    auto top = vm.getStackTop();
    EXPECT_EQ(valueToString(top), "not_defined");
}

TEST(EdictVM, StrictLookupReturnsNullForUndefinedSymbol) {
    EdictVM vm;
    int res = runCode(vm, "strict! not_defined");
    EXPECT_FALSE(res & 0x02);
    EXPECT_EQ(vm.getResourceDepth(VMRES_STATE), 0u);
    EXPECT_TRUE(isNullValue(vm.getStackTop()));
}

TEST(EdictVM, StrictLookupReturnsNullForUndefinedDottedPath) {
    EdictVM vm;
    int res = runCode(vm, R"({"nested":{"value":"ok"}} @root strict! root.nested.missing)");
    EXPECT_FALSE(res & 0x02);
    EXPECT_EQ(vm.getResourceDepth(VMRES_STATE), 0u);
    EXPECT_TRUE(isNullValue(vm.getStackTop()));
}

TEST(EdictVM, RefLookupReadsPlainDottedPathsAndNewestVersions) {
    EdictVM vm;
    int res = runCode(vm, R"({"nested":{"value":"old"}} @root {"nested":{"value":"new"}} @root root.nested.value)");
    ASSERT_FALSE(res & VM_ERROR) << vm.getError();
    EXPECT_EQ(valueToString(vm.getStackTop()), "new");
}

TEST(EdictVM, RefLookupRetriesNextScopeAfterPartialDottedPathMiss) {
    auto outerNested = agentc::createNullValue();
    agentc::addNamedItem(outerNested, "other", agentc::createStringValue("inner"));
    auto outerScope = agentc::createNullValue();
    agentc::addNamedItem(outerScope, "nested", outerNested);

    auto baseNested = agentc::createNullValue();
    agentc::addNamedItem(baseNested, "value", agentc::createStringValue("outer"));
    auto baseScope = agentc::createNullValue();
    agentc::addNamedItem(baseScope, "nested", baseNested);

    EdictVM vm(outerScope, {baseScope});
    agentc::Cursor expected(baseScope);
    ASSERT_TRUE(expected.resolve("nested.value"));
    int res = runCode(vm, "strict! nested.value");
    ASSERT_FALSE(res & VM_ERROR) << vm.getError();
    EXPECT_EQ(vm.getResourceDepth(VMRES_STATE), 0u);
    EXPECT_EQ(vm.getStackTop().getSlabId(), expected.getValue().getSlabId());
    EXPECT_EQ(valueToString(vm.getStackTop()), "outer");
}

TEST(EdictVM, RefLookupRebindingAndNullValueAreSuccessful) {
    auto scope = agentc::createNullValue();
    agentc::addNamedItem(scope, "name", agentc::createStringValue("old"));
    auto rebound = agentc::createStringValue("new");
    agentc::addNamedItem(scope, "name", rebound);
    agentc::Cursor expected(scope);
    ASSERT_TRUE(expected.resolve("name"));

    EdictVM vm(scope);
    int res = runCode(vm, "name");
    ASSERT_FALSE(res & VM_ERROR) << vm.getError();
    EXPECT_EQ(vm.getStackTop().getSlabId(), expected.getValue().getSlabId());
    EXPECT_EQ(vm.getStackTop().getSlabId(), rebound.getSlabId());
    EXPECT_EQ(valueToString(vm.getStackTop()), "new");

    auto nullScope = agentc::createNullValue();
    auto actualNull = agentc::createNullValue();
    agentc::addNamedItem(nullScope, "present", actualNull);
    EdictVM nullVm(nullScope);
    res = runCode(nullVm, "strict! present");
    ASSERT_FALSE(res & VM_ERROR) << nullVm.getError();
    EXPECT_EQ(nullVm.getResourceDepth(VMRES_STATE), 0u);
    EXPECT_EQ(nullVm.getStackTop().getSlabId(), actualNull.getSlabId());
    EXPECT_TRUE(isNullValue(nullVm.getStackTop()));
}

TEST(EdictVM, RefLookupKeepsCursorFallbackForSpecialPathSyntax) {
    EdictVM vm;
    int res = runCode(vm, "[first]@item [last]@item -item");
    ASSERT_FALSE(res & VM_ERROR) << vm.getError();
    EXPECT_EQ(valueToString(vm.getStackTop()), "first");
}

TEST(EdictVM, StrictFailLookupPushesNullAndFailureState) {
    EdictVM vm;
    int res = runCode(vm, "strict_fail! not_defined");
    EXPECT_FALSE(res & 0x02);
    EXPECT_EQ(vm.getResourceDepth(VMRES_STATE), 1u);
    EXPECT_TRUE(isNullValue(vm.getStackTop()));
}

TEST(EdictVM, LaxLookupStillFallsBackAfterStrictMode) {
    EdictVM vm;
    int res = runCode(vm, "strict! not_defined / lax! missing_again");
    EXPECT_FALSE(res & 0x02);
    EXPECT_EQ(vm.getResourceDepth(VMRES_STATE), 0u);
    EXPECT_EQ(valueToString(vm.getStackTop()), "missing_again");
}

TEST(EdictVM, RemoveSymbol) {
    EdictVM vm;
    int res = runCode(vm, "[hello]@x /x x");
    EXPECT_FALSE(res & 0x02);
    auto top = vm.getStackTop();
    EXPECT_EQ(valueToString(top), "x");
}

TEST(EdictVM, RemoveTopOfStack) {
    EdictVM vm;
    int res = runCode(vm, "1 2 3 /");
    EXPECT_FALSE(res & 0x02);
    EXPECT_EQ(vm.getStackSize(), 2);
    auto top = vm.getStackTop();
    EXPECT_TRUE(bool(top));
}

TEST(EdictVM, PopIsNotAStackDiscardKeyword) {
    EdictVM vm;
    int res = runCode(vm, "'sentinel pop");
    EXPECT_FALSE(res & 0x02);
    EXPECT_EQ(vm.getStackSize(), 2);
    EXPECT_EQ(valueToString(vm.getStackTop()), "pop");
}

TEST(EdictVM, ConcatenatedPrefixSigilsApplyToSameIdentifierInOrder) {
    EdictVM vm;
    int res = runCode(vm, "[x]@a [y]/@a a");
    EXPECT_FALSE(res & 0x02);
    EXPECT_EQ(valueToString(vm.getStackTop()), "y");
}

TEST(EdictVM, ConcatenatedRemoveAssignDoesNotPopReplacementValue) {
    EdictVM vm;
    int res = runCode(vm, "[old]@a [new]/@a a");
    EXPECT_FALSE(res & 0x02);
    EXPECT_EQ(valueToString(vm.getStackTop()), "new");
}

TEST(EdictVM, ConcatenatedMultipleRemovesApplyToSameIdentifier) {
    EdictVM vm;
    int res = runCode(vm, "[x]@a [y]@a [z]@a //a a");
    EXPECT_FALSE(res & 0x02);
    EXPECT_EQ(valueToString(vm.getStackTop()), "x");
}

TEST(EdictVM, TailPrefixedLookupReadsDictionaryValueTail) {
    EdictVM vm;
    int res = runCode(vm, "[x]@a [y]@a [z]@a -a");
    EXPECT_FALSE(res & 0x02);
    EXPECT_EQ(valueToString(vm.getStackTop()), "x");
}

TEST(EdictVM, TailPrefixedAssignmentAddsDictionaryValueTail) {
    EdictVM vm;
    int res = runCode(vm, "[x]@a [y]@a [z]@a [t]@-a -a");
    EXPECT_FALSE(res & 0x02);
    EXPECT_EQ(valueToString(vm.getStackTop()), "t");
}

TEST(EdictVM, TailPrefixedRemoveDiscardsDictionaryValueTail) {
    EdictVM vm;
    int res = runCode(vm, "[x]@a [y]@a [z]@a /-a -a");
    EXPECT_FALSE(res & 0x02);
    EXPECT_EQ(valueToString(vm.getStackTop()), "y");
}

TEST(EdictVM, TailPrefixedRemoveAssignReplacesDictionaryValueTail) {
    EdictVM vm;
    int res = runCode(vm, "[x]@a [y]@a [z]@a [t]/@-a -a");
    EXPECT_FALSE(res & 0x02);
    EXPECT_EQ(valueToString(vm.getStackTop()), "t");
}

TEST(EdictVM, TailPrefixedRemoveCleansUpWhenHistoryBecomesEmpty) {
    EdictVM vm;
    int res = runCode(vm, "[x]@a [y]@a [z]@a ///-a strict! a");
    EXPECT_FALSE(res & 0x02);
    EXPECT_TRUE(isNullValue(vm.getStackTop()));
}

TEST(EdictVM, SpliceNameSyntaxStillWorksAfterPrefixChainParsing) {
    EdictVM vm;
    int res = runCode(vm, "[] @collector [^collector^] @capture capture([one] [two]) collector to_json!");
    EXPECT_FALSE(res & 0x02);
    EXPECT_NE(valueToString(vm.getStackTop()).find("one"), std::string::npos);
    EXPECT_NE(valueToString(vm.getStackTop()).find("two"), std::string::npos);
}

TEST(EdictVM, DeferredEvalWithMethodCall) {
    EdictVM vm;
    int res = runCode(vm, "[!]@myeval [dup]@twice myeval([hello] twice)");
    EXPECT_FALSE(res & 0x02);
    auto top = vm.getStackTop();
    EXPECT_EQ(valueToString(top), "hello");

    BytecodeBuffer popCode;
    popCode.addOp(VMOP_POP);
    res = vm.execute(popCode);
    EXPECT_FALSE(res & 0x02);
    top = vm.getStackTop();
    EXPECT_EQ(valueToString(top), "hello");
}

TEST(EdictVM, NestedEvalUsesCodeStack) {
    EdictVM vm;
    int res = runCode(vm, "[[hello]!]!");
    EXPECT_FALSE(res & 0x02);
    auto top = vm.getStackTop();
    EXPECT_EQ(valueToString(top), "hello");
}

// ======================================================================
// G058 — freeze builtin tests
// ======================================================================

TEST(FreezeBuiltin, FreezeMakesValueReadOnly) {
    EdictVM vm;
    EdictCompiler compiler;
    // Push a dict, then freeze it.  The frozen value is still on the stack.
    int state = vm.execute(compiler.compile("{\"a\": \"1\"} freeze!"));
    ASSERT_FALSE(state & VM_ERROR) << vm.getError();

    auto top = vm.getStackTop();
    ASSERT_TRUE(bool(top));
    EXPECT_TRUE(top->isReadOnly());
}

TEST(FreezeBuiltin, FrozenValueCanStillBeRead) {
    EdictVM vm;
    EdictCompiler compiler;
    int state = vm.execute(compiler.compile("{\"a\": \"hello\"} freeze! @frozen / frozen"));
    ASSERT_FALSE(state & VM_ERROR) << vm.getError();

    auto top = vm.getStackTop();
    ASSERT_TRUE(bool(top));
    EXPECT_TRUE(top->isReadOnly());
    auto item = top->find("a");
    ASSERT_TRUE(bool(item));
    auto val = item->getValue(false, false);
    ASSERT_TRUE(bool(val));
    EXPECT_EQ(std::string(static_cast<char*>(val->getData()), val->getLength()), "hello");
}

TEST(FreezeBuiltin, FreezeIsIdempotentOnAlreadyFrozen) {
    EdictVM vm;
    EdictCompiler compiler;
    // Double-freeze should not crash or produce errors.
    int state = vm.execute(compiler.compile("{} freeze! freeze! @x / x"));
    ASSERT_FALSE(state & VM_ERROR) << vm.getError();

    auto top = vm.getStackTop();
    ASSERT_TRUE(bool(top));
    EXPECT_TRUE(top->isReadOnly());
}

TEST(FreezeBuiltin, FreezeMarksBracketThunkReadOnly) {
    EdictVM vm;
    EdictCompiler compiler;

    int state = vm.execute(compiler.compile("[ 'x ] freeze!"));
    ASSERT_FALSE(state & VM_ERROR) << vm.getError();

    auto top = vm.getStackTop();
    ASSERT_TRUE(bool(top));
    EXPECT_TRUE(top->isReadOnly());
}

TEST(FreezeBuiltin, CopyOfFrozenValueReturnsSameSlab) {
    EdictVM vm;
    EdictCompiler compiler;
    // After freezing, the value is on the stack.  Pop it, check that
    // copy() returns the same node (O(1) share path).
    int state = vm.execute(compiler.compile("{\"k\": \"v\"} freeze!"));
    ASSERT_FALSE(state & VM_ERROR) << vm.getError();

    auto frozen = vm.popData();
    ASSERT_TRUE(bool(frozen));
    ASSERT_TRUE(frozen->isReadOnly());

    SlabId original = frozen.getSlabId();
    CPtr<agentc::ListreeValue> copied = frozen->copy();
    EXPECT_EQ(copied.getSlabId(), original);
}

TEST(FreezeBuiltin, PathRemoveCannotMutateFrozenObject) {
    EdictVM vm;
    EdictCompiler compiler;
    int state = vm.execute(compiler.compile("{\"a\":\"1\"} freeze! @f / f.a /f.a f to_json!"));
    ASSERT_FALSE(state & VM_ERROR) << vm.getError();

    auto top = vm.getStackTop();
    ASSERT_TRUE(bool(top));
    EXPECT_EQ(valueToString(top), "{\"a\":\"1\"}");
}

TEST(FreezeBuiltin, PrefixRemoveHeadCannotMutateFrozenObjectHistory) {
    EdictVM vm;
    EdictCompiler compiler;
    int state = vm.execute(compiler.compile("{\"a\":\"1\"} freeze! @f / f.a //f.a f to_json!"));
    ASSERT_FALSE(state & VM_ERROR) << vm.getError();

    auto top = vm.getStackTop();
    ASSERT_TRUE(bool(top));
    EXPECT_EQ(valueToString(top), "{\"a\":\"1\"}");
}

TEST(SharingTest, CrossVMSharedReadOnlyBranch) {
    auto shared = agentc::createListValue();
    shared->put(agentc::createStringValue("data"));
    shared->setReadOnly(true);
    
    agentc::edict::EdictVM vm1(shared);
    agentc::edict::EdictVM vm2(shared);
    
    auto val1 = vm1.getCursor().getValue()->get(false, false);
    auto val2 = vm2.getCursor().getValue()->get(false, false);
    
    std::string s1((char*)val1->getData(), val1->getLength());
    std::string s2((char*)val2->getData(), val2->getLength());
    
    EXPECT_EQ(s1, "data");
    EXPECT_EQ(s2, "data");
}
