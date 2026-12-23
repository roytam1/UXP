/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "nsConditionTree.h"

#include "nsString.h"

using namespace mozilla;

// Serialisation precedence; a child binding less tightly than its parent gets
// parentheses.  A right child of equal precedence gets them too, so that the
// printed form parses back to the same tree.
static uint8_t
ConditionPrecedence(nsConditionTree::Kind aKind)
{
  switch (aKind) {
    case nsConditionTree::eOr:
      return 1;
    case nsConditionTree::eAnd:
      return 2;
    case nsConditionTree::eNot:
      return 3;
    case nsConditionTree::eFeature:
    case nsConditionTree::eStyle:
    case nsConditionTree::eGeneralEnclosed:
      return 4;
  }
  MOZ_ASSERT_UNREACHABLE("unexpected kind");
  return 4;
}

nsConditionTree::nsConditionTree(Kind aKind)
  : mKind(aKind)
{
}

/* static */ already_AddRefed<nsConditionTree>
nsConditionTree::CreateFeature(const nsMediaExpression& aExpression)
{
  RefPtr<nsConditionTree> node = new nsConditionTree(eFeature);
  node->mExpression = aExpression;
  return node.forget();
}

/* static */ already_AddRefed<nsConditionTree>
nsConditionTree::CreateStyle(const nsAString& aText, const StyleQuery& aQuery)
{
  RefPtr<nsConditionTree> node = new nsConditionTree(eStyle);
  node->mStyle.AssignLiteral("style(");
  node->mStyle.Append(aText);
  node->mStyle.Append(')');
  node->mStyleQuery = aQuery;
  return node.forget();
}

/* static */ already_AddRefed<nsConditionTree>
nsConditionTree::CreateGeneralEnclosed(const nsAString& aText)
{
  RefPtr<nsConditionTree> node = new nsConditionTree(eGeneralEnclosed);
  node->mGeneralEnclosed.Assign(aText);
  return node.forget();
}

/* static */ already_AddRefed<nsConditionTree>
nsConditionTree::CreateNot(already_AddRefed<nsConditionTree> aOperand)
{
  RefPtr<nsConditionTree> operand = aOperand;
  if (!operand) {
    return nullptr;
  }
  RefPtr<nsConditionTree> node = new nsConditionTree(eNot);
  if (!node->mOperands.AppendElement(operand)) {
    return nullptr;
  }
  return node.forget();
}

/* static */ already_AddRefed<nsConditionTree>
nsConditionTree::CreateJunction(
    Kind aKind, nsTArray<RefPtr<nsConditionTree>>& aOperands)
{
  MOZ_ASSERT(aKind == eAnd || aKind == eOr);
  if (aOperands.IsEmpty()) {
    return nullptr;
  }
  if (aOperands.Length() == 1) {
    RefPtr<nsConditionTree> only = aOperands[0].forget();
    aOperands.Clear();
    return only.forget();
  }
  for (const RefPtr<nsConditionTree>& operand : aOperands) {
    if (!operand) {
      return nullptr;
    }
  }
  RefPtr<nsConditionTree> node = new nsConditionTree(aKind);
  node->mOperands.SwapElements(aOperands);
  return node.forget();
}

ConditionEval
nsConditionTree::Matches(nsConditionEvaluator& aEvaluator) const
{
  switch (mKind) {
    case eFeature:
      return aEvaluator.EvaluateFeature(mExpression);

    case eStyle:
      return aEvaluator.EvaluateStyle(*this);

    case eGeneralEnclosed:
      // Nothing here understands it, so it can never be answered.  Unknown
      // rather than false: <general-enclosed> is assigned unknown, and the
      // conditions use Kleene logic so that "not foo(bar)" stays unknown
      // instead of turning into a match.
      return ConditionEval::Unknown;

    case eNot:
      MOZ_ASSERT(mOperands.Length() == 1);
      return NegateConditionEval(mOperands[0]->Matches(aEvaluator));

    case eAnd: {
      bool unknown = false;
      for (const RefPtr<nsConditionTree>& operand : mOperands) {
        ConditionEval result = operand->Matches(aEvaluator);
        if (result == ConditionEval::False) {
          return ConditionEval::False;
        }
        if (result == ConditionEval::Unknown) {
          unknown = true;
        }
      }
      return unknown ? ConditionEval::Unknown : ConditionEval::True;
    }

    case eOr: {
      bool unknown = false;
      for (const RefPtr<nsConditionTree>& operand : mOperands) {
        ConditionEval result = operand->Matches(aEvaluator);
        if (result == ConditionEval::True) {
          return ConditionEval::True;
        }
        if (result == ConditionEval::Unknown) {
          unknown = true;
        }
      }
      return unknown ? ConditionEval::Unknown : ConditionEval::False;
    }
  }
  MOZ_ASSERT_UNREACHABLE("unexpected kind");
  return ConditionEval::False;
}

uint32_t
nsConditionTree::CountLeaves() const
{
  if (mKind == eFeature || mKind == eStyle || mKind == eGeneralEnclosed) {
    return 1;
  }
  uint32_t count = 0;
  for (const RefPtr<nsConditionTree>& operand : mOperands) {
    count += operand->CountLeaves();
  }
  return count;
}

static void
AppendConditionToString(nsAString& aString,
                        const nsConditionTree& aCondition,
                        uint8_t aParentPrecedence, bool aRightChild)
{
  const nsConditionTree::Kind kind = aCondition.GetKind();
  const uint8_t precedence = ConditionPrecedence(kind);
  bool parenthesize;
  if (kind == nsConditionTree::eStyle ||
      kind == nsConditionTree::eGeneralEnclosed) {
    parenthesize = false;          // both carry their own parentheses
  } else if (kind == nsConditionTree::eFeature) {
    parenthesize = true;           // <query-in-parens>
  } else {
    parenthesize = precedence < aParentPrecedence ||
                   (precedence == aParentPrecedence && aRightChild);
  }

  if (parenthesize) {
    aString.Append('(');
  }

  switch (aCondition.GetKind()) {
    case nsConditionTree::eFeature:
      AppendMediaExpressionToString(aString, aCondition.GetExpression());
      break;

    case nsConditionTree::eStyle:
      aString.Append(aCondition.GetStyleText());
      break;

    case nsConditionTree::eGeneralEnclosed:
      aString.Append(aCondition.GetGeneralEnclosedText());
      break;

    case nsConditionTree::eNot:
      aString.AppendLiteral("not ");
      AppendConditionToString(aString, *aCondition.GetOperands()[0],
                              precedence, true);
      break;

    case nsConditionTree::eAnd:
    case nsConditionTree::eOr: {
      const bool isAnd = aCondition.GetKind() == nsConditionTree::eAnd;
      const nsTArray<RefPtr<nsConditionTree>>& operands =
        aCondition.GetOperands();
      for (uint32_t i = 0; i < operands.Length(); ++i) {
        if (i > 0) {
          if (isAnd) {
            aString.AppendLiteral(" and ");
          } else {
            aString.AppendLiteral(" or ");
          }
        }
        AppendConditionToString(aString, *operands[i], precedence, i > 0);
      }
      break;
    }
  }

  if (parenthesize) {
    aString.Append(')');
  }
}

void
nsConditionTree::AppendToString(nsAString& aString) const
{
  AppendConditionToString(aString, *this, 0, false);
}

size_t
nsConditionTree::SizeOfExcludingThis(MallocSizeOf aMallocSizeOf) const
{
  size_t n = mOperands.ShallowSizeOfExcludingThis(aMallocSizeOf);
  for (const RefPtr<nsConditionTree>& operand : mOperands) {
    n += operand->SizeOfIncludingThis(aMallocSizeOf);
  }
  n += mStyle.SizeOfExcludingThisIfUnshared(aMallocSizeOf);
  n += mStyleQuery.mName.SizeOfExcludingThisIfUnshared(aMallocSizeOf);
  n += mStyleQuery.mValueText.SizeOfExcludingThisIfUnshared(aMallocSizeOf);
  n += mGeneralEnclosed.SizeOfExcludingThisIfUnshared(aMallocSizeOf);
  return n;
}