/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/*
 * Immutable tree representation of a container query condition.
 *
 * A media query stores its conditions as a flat conjunction of
 * nsMediaExpression with a single negation flag on the query, so it cannot
 * represent "not (width > 10px) and (height > 10px)": the negation applies to
 * the whole query rather than to one operand.  Container queries are parsed
 * into this tree instead, which keeps arbitrary nesting of not/and/or, and
 * matching is a plain recursive walk over the nodes.
 *
 * Nodes are immutable once built.  The parser hands out already_AddRefed<> and
 * consumers only ever hold const pointers, so a tree can be shared by rule and
 * sheet cloning without being copied.
 */

#ifndef nsConditionTree_h_
#define nsConditionTree_h_

#include "nsTArray.h"
#include "nsString.h"
#include "nsMediaExpression.h"
#include "nsCSSPropertyID.h"
#include "nsCSSValue.h"
#include "mozilla/CSSVariableDeclarations.h"
#include "mozilla/Attributes.h"
#include "mozilla/MemoryReporting.h"
#include "mozilla/RefCounted.h"
#include "mozilla/RefPtr.h"

/**
 * Three-valued result of matching one node.  Unknown means the feature cannot
 * be answered by the selected container at all -- a block-axis feature against
 * an inline-size container, an unsupported feature name, a missing value -- and
 * is kept distinct from False so that "not (unknown)" stays unknown instead of
 * turning into a match.
 */
enum class ConditionEval : uint8_t {
  False,
  True,
  Unknown
};

inline ConditionEval
NegateConditionEval(ConditionEval aEval)
{
  switch (aEval) {
    case ConditionEval::False:
      return ConditionEval::True;
    case ConditionEval::True:
      return ConditionEval::False;
    case ConditionEval::Unknown:
      return ConditionEval::Unknown;
  }
  return ConditionEval::Unknown;
}

class nsConditionTree;

/**
 * Evaluates one leaf.  Implemented by the rule processor, which owns container
 * resolution, the size logic and the computed-style lookup.
 *
 * Size features and style features are resolved against different containers
 * -- a size container and the nearest style container respectively -- so each
 * gets its own entry point rather than sharing a resolved container.
 */
class nsConditionEvaluator
{
public:
  virtual ConditionEval EvaluateFeature(const nsMediaExpression& aExpression) = 0;
  virtual ConditionEval EvaluateStyle(const nsConditionTree& aCondition) = 0;

protected:
  virtual ~nsConditionEvaluator() {}
};

/**
 * One style() query, parsed.
 *
 * The body text is kept for serialisation, but matching never re-reads it: the
 * capture has already flattened the tokens to single-spaced text, so strings,
 * urls and calc() spacing cannot be trusted as a serialisation.  Parsing it
 * once, here, into a name and a value means matching compares values.
 */
struct StyleQuery
{
  // "--x" for a custom property, otherwise the longhand's own name.
  nsString mName;
  // eCSSPropertyExtra_variable for a custom property, else the longhand.
  nsCSSPropertyID mProperty = eCSSProperty_UNKNOWN;
  // False for the bare "style(--x)" form, which only asks for a value to be
  // set rather than for a particular one.
  bool mHasValue = true;
  // Only meaningful for a custom property: 'initial' and friends are matched by
  // type, so that "style(--x: initial)" is not read as the token stream
  // "initial".
  mozilla::CSSVariableDeclarations::Type mValueType =
    mozilla::CSSVariableDeclarations::eTokenStream;
  // The custom property value, as a token stream.
  nsString mValueText;
  // The longhand value.
  nsCSSValue mValue;
  // Comparison for the "--x > 0" form; eNone for "name: value" and "name".
  enum StyleQueryOperator : uint8_t {
    eNone,
    eEquals,
    eLessThan,
    eLessThanEqual,
    eGreaterThan,
    eGreaterThanEqual
  };
  StyleQueryOperator mOperator = eNone;
};

// One @container condition pair: an optional name and an optional condition.
// A rule may hold several, comma separated, and matches if any of them does.
struct ConditionPair
{
  nsString mName;
  RefPtr<nsConditionTree> mCondition;
};

// The comma-separated alternatives of one @container block.  Any of them may
// match.
using ConditionGroup = nsTArray<ConditionPair>;
// The @container blocks a rule sits in, outermost first.  Every group must
// match; nesting is a conjunction even though a group is a disjunction.
using ConditionSet = nsTArray<ConditionGroup>;

class nsConditionTree final
{
public:
  enum Kind : uint8_t {
    eFeature,
    eStyle,
    eGeneralEnclosed,
    eNot,
    eAnd,
    eOr
  };

  NS_INLINE_DECL_REFCOUNTING(nsConditionTree)

  static already_AddRefed<nsConditionTree>
  CreateFeature(const nsMediaExpression& aExpression);
  // A style() query: aText is the body as written, aQuery the parsed form.
  static already_AddRefed<nsConditionTree>
  CreateStyle(const nsAString& aText, const StyleQuery& aQuery);
  // A <general-enclosed> leaf.  aText is the whole construct as written,
  // function name and parentheses included.
  static already_AddRefed<nsConditionTree>
  CreateGeneralEnclosed(const nsAString& aText);
  static already_AddRefed<nsConditionTree>
  CreateNot(already_AddRefed<nsConditionTree> aOperand);
  // Consumes aOperands.  Returns the single operand unwrapped when only one is
  // given, so a lone condition never grows a junction node.
  static already_AddRefed<nsConditionTree>
  CreateJunction(Kind aKind, nsTArray<RefPtr<nsConditionTree>>& aOperands);

  Kind GetKind() const { return mKind; }

  const nsMediaExpression& GetExpression() const
  {
    MOZ_ASSERT(mKind == eFeature);
    return mExpression;
  }

  const nsTArray<RefPtr<nsConditionTree>>& GetOperands() const
  {
    return mOperands;
  }

  const nsString& GetStyleText() const
  {
    MOZ_ASSERT(mKind == eStyle);
    return mStyle;
  }

  const StyleQuery& GetStyle() const
  {
    MOZ_ASSERT(mKind == eStyle);
    return mStyleQuery;
  }

  const nsString& GetGeneralEnclosedText() const
  {
    MOZ_ASSERT(mKind == eGeneralEnclosed);
    return mGeneralEnclosed;
  }

  ConditionEval Matches(nsConditionEvaluator& aEvaluator) const;

  void AppendToString(nsAString& aString) const;

  uint32_t CountLeaves() const;

  size_t SizeOfExcludingThis(mozilla::MallocSizeOf aMallocSizeOf) const;
  size_t SizeOfIncludingThis(mozilla::MallocSizeOf aMallocSizeOf) const
  {
    return SizeOfExcludingThis(aMallocSizeOf) + aMallocSizeOf(this);
  }

private:
  explicit nsConditionTree(Kind aKind);
  ~nsConditionTree() {}

  Kind mKind;
  // Only meaningful for eFeature.
  nsMediaExpression mExpression;
  // Only meaningful for eStyle; includes the "style(" and ")".
  nsString mStyle;
  // Only meaningful for eStyle.
  StyleQuery mStyleQuery;
  // Only meaningful for eGeneralEnclosed; includes its own parentheses.
  nsString mGeneralEnclosed;
  // Exactly one operand for eNot, two or more for eAnd and eOr.
  nsTArray<RefPtr<nsConditionTree>> mOperands;
};

#endif /* nsConditionTree_h_ */