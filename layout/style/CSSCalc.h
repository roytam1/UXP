/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#ifndef CSSCalc_h_
#define CSSCalc_h_

#include "nsCSSValue.h"
#include "nsStyleCoord.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <math.h>

namespace mozilla {

namespace css {

/**
 * ComputeCalc computes the result of a calc() expression tree.
 *
 * It is templatized over a CalcOps class that is expected to provide:
 *
 *   // input_type and input_array_type have a bunch of very specific
 *   // expectations (which happen to be met by two classes (nsCSSValue
 *   // and nsStyleCoord).  There must be methods (roughly):
 *   //   input_array_type* input_type::GetArrayValue();
 *   //   uint32_t input_array_type::Count() const;
 *   //   input_type& input_array_type::Item(uint32_t);
 *   typedef ... input_type;
 *   typedef ... input_array_type;
 *
 *   typedef ... result_type;
 *
 *   // GetUnit(avalue) must return the correct nsCSSUnit for any
 *   // value that represents a calc tree node (eCSSUnit_Calc*).  For
 *   // other nodes, it may return any non eCSSUnit_Calc* unit.
 *   static nsCSSUnit GetUnit(const input_type& aValue);
 *
 *   result_type
 *   MergeAdditive(nsCSSUnit aCalcFunction,
 *                 result_type aValue1, result_type aValue2);
 *
 *   result_type
 *   MergeMultiplicativeL(nsCSSUnit aCalcFunction,
 *                        float aValue1, result_type aValue2);
 *
 *   result_type
 *   MergeMultiplicativeR(nsCSSUnit aCalcFunction,
 *                        result_type aValue1, float aValue2);
 *
 *   result_type
 *   MergeMinMax(nsCSSUnit aCalcFunction,
 *               result_type aValue1, result_type aValue2);
 *
 *   result_type
 *   MergeClamp(result_type aMin, result_type aCenter, result_type aMax);
 *
 *   result_type
 *   ComputeLeafValue(const input_type& aValue);
 *
 *   float
 *   ComputeNumber(const input_type& aValue);
 *
 * The CalcOps methods might compute the calc() expression down to a
 * number, reduce some parts of it to a number but replicate other
 * parts, or produce a tree with a different data structure (for
 * example, nsCSS* for specified values vs nsStyle* for computed
 * values).
 *
 * For each leaf in the calc() expression, ComputeCalc will call either
 * ComputeNumber (when the leaf is the left side of a Times_L or the
 * right side of a Times_R or Divided) or ComputeLeafValue (otherwise).
 * (The CalcOps in the CSS parser that reduces purely numeric
 * expressions in turn calls ComputeCalc on numbers; other ops can
 * presume that expressions in the number positions have already been
 * normalized to a single numeric value and derive from
 * NumbersAlreadyNormalizedCalcOps.)
 *
 * For non-leaves, one of the Merge functions will be called:
 *   MergeAdditive for Plus and Minus
 *   MergeMultiplicativeL for Times_L (number * value)
 *   MergeMultiplicativeR for Times_R (value * number) and Divided
 *   MergeMinMax for Min and Max
 *   MergeClamp for Clamp
 */
template <class CalcOps>
static typename CalcOps::result_type
ComputeCalc(const typename CalcOps::input_type& aValue, CalcOps &aOps)
{
  switch (CalcOps::GetUnit(aValue)) {
    case eCSSUnit_Calc: {
      typename CalcOps::input_array_type *arr = aValue.GetArrayValue();
      MOZ_ASSERT(arr->Count() == 1, "unexpected length");
      return ComputeCalc(arr->Item(0), aOps);
    }
    case eCSSUnit_Calc_Plus:
    case eCSSUnit_Calc_Minus: {
      typename CalcOps::input_array_type *arr = aValue.GetArrayValue();
      MOZ_ASSERT(arr->Count() == 2, "unexpected length");
      typename CalcOps::result_type lhs = ComputeCalc(arr->Item(0), aOps),
                                    rhs = ComputeCalc(arr->Item(1), aOps);
      return aOps.MergeAdditive(CalcOps::GetUnit(aValue), lhs, rhs);
    }
    case eCSSUnit_Calc_Times_L: {
      typename CalcOps::input_array_type *arr = aValue.GetArrayValue();
      MOZ_ASSERT(arr->Count() == 2, "unexpected length");
      float lhs = aOps.ComputeNumber(arr->Item(0));
      typename CalcOps::result_type rhs = ComputeCalc(arr->Item(1), aOps);
      return aOps.MergeMultiplicativeL(CalcOps::GetUnit(aValue), lhs, rhs);
    }
    case eCSSUnit_Calc_Times_R:
    case eCSSUnit_Calc_Divided: {
      typename CalcOps::input_array_type *arr = aValue.GetArrayValue();
      MOZ_ASSERT(arr->Count() == 2, "unexpected length");
      typename CalcOps::result_type lhs = ComputeCalc(arr->Item(0), aOps);
      float rhs = aOps.ComputeNumber(arr->Item(1));
      return aOps.MergeMultiplicativeR(CalcOps::GetUnit(aValue), lhs, rhs);
    }
    case eCSSUnit_Calc_Min:
    case eCSSUnit_Calc_Max: {
      typename CalcOps::input_array_type *arr = aValue.GetArrayValue();
      MOZ_ASSERT(arr->Count() >= 1, "unexpected length");
      typename CalcOps::result_type result = ComputeCalc(arr->Item(0), aOps);
      for (uint32_t i = 1; i < arr->Count(); ++i) {
        typename CalcOps::result_type next = ComputeCalc(arr->Item(i), aOps);
        result = aOps.MergeMinMax(CalcOps::GetUnit(aValue), result, next);
      }
      return result;
    }
    case eCSSUnit_Calc_Clamp: {
      typename CalcOps::input_array_type *arr = aValue.GetArrayValue();
      MOZ_ASSERT(arr->Count() == 3, "unexpected length");
      typename CalcOps::result_type min = ComputeCalc(arr->Item(0), aOps);
      typename CalcOps::result_type center = ComputeCalc(arr->Item(1), aOps);
      typename CalcOps::result_type max = ComputeCalc(arr->Item(2), aOps);
      return aOps.MergeClamp(min, center, max);
    }
    case eCSSUnit_Calc_Abs: {
      typename CalcOps::input_array_type *arr = aValue.GetArrayValue();
      MOZ_ASSERT(arr->Count() == 1, "unexpected length");
      return aOps.MergeAbs(ComputeCalc(arr->Item(0), aOps));
    }
    case eCSSUnit_Calc_Sign: {
      typename CalcOps::input_array_type *arr = aValue.GetArrayValue();
      MOZ_ASSERT(arr->Count() == 1, "unexpected length");
      return aOps.MergeSign(ComputeCalc(arr->Item(0), aOps));
    }
    case eCSSUnit_Calc_Round_Nearest:
    case eCSSUnit_Calc_Round_Up:
    case eCSSUnit_Calc_Round_Down:
    case eCSSUnit_Calc_Round_ToZero: {
      typename CalcOps::input_array_type *arr = aValue.GetArrayValue();
      MOZ_ASSERT(arr->Count() == 2, "unexpected length");
      typename CalcOps::result_type a = ComputeCalc(arr->Item(0), aOps);
      typename CalcOps::result_type b = ComputeCalc(arr->Item(1), aOps);
      return aOps.MergeRound(CalcOps::GetUnit(aValue), a, b);
    }
    case eCSSUnit_Calc_Mod:
    case eCSSUnit_Calc_Rem: {
      typename CalcOps::input_array_type *arr = aValue.GetArrayValue();
      MOZ_ASSERT(arr->Count() == 2, "unexpected length");
      typename CalcOps::result_type a = ComputeCalc(arr->Item(0), aOps);
      typename CalcOps::result_type b = ComputeCalc(arr->Item(1), aOps);
      return aOps.MergeModRem(CalcOps::GetUnit(aValue), a, b);
    }
    case eCSSUnit_Calc_Hypot: {
      typename CalcOps::input_array_type *arr = aValue.GetArrayValue();
      MOZ_ASSERT(arr->Count() >= 1, "unexpected length");
      AutoTArray<typename CalcOps::result_type, 4> values;
      for (uint32_t i = 0; i < arr->Count(); ++i) {
        values.AppendElement(ComputeCalc(arr->Item(i), aOps));
      }
      return aOps.MergeHypot(values);
    }
    case eCSSUnit_Calc_Atan2: {
      typename CalcOps::input_array_type *arr = aValue.GetArrayValue();
      MOZ_ASSERT(arr->Count() == 2, "unexpected length");
      typename CalcOps::result_type y = ComputeCalc(arr->Item(0), aOps);
      typename CalcOps::result_type x = ComputeCalc(arr->Item(1), aOps);
      return aOps.MergeAtan2(y, x);
    }
    default: {
      return aOps.ComputeLeafValue(aValue);
    }
  }
}

/**
 * The input unit operation for input_type being nsCSSValue.
 */
struct CSSValueInputCalcOps
{
  typedef nsCSSValue input_type;
  typedef nsCSSValue::Array input_array_type;

  static nsCSSUnit GetUnit(const nsCSSValue& aValue)
  {
    return aValue.GetUnit();
  }

};

/**
 * Basic*CalcOps provide a partial implementation of the CalcOps
 * template parameter to ComputeCalc, for those callers whose merging
 * just consists of mathematics (rather than tree construction).
 */

struct BasicCoordCalcOps
{
  typedef nscoord result_type;

  result_type
  MergeAdditive(nsCSSUnit aCalcFunction,
                result_type aValue1, result_type aValue2)
  {
    if (aCalcFunction == eCSSUnit_Calc_Plus) {
      return NSCoordSaturatingAdd(aValue1, aValue2);
    }
    MOZ_ASSERT(aCalcFunction == eCSSUnit_Calc_Minus,
               "unexpected unit");
    return NSCoordSaturatingSubtract(aValue1, aValue2, 0);
  }

  result_type
  MergeMultiplicativeL(nsCSSUnit aCalcFunction,
                       float aValue1, result_type aValue2)
  {
    MOZ_ASSERT(aCalcFunction == eCSSUnit_Calc_Times_L,
               "unexpected unit");
    return NSCoordSaturatingMultiply(aValue2, aValue1);
  }

  result_type
  MergeMultiplicativeR(nsCSSUnit aCalcFunction,
                       result_type aValue1, float aValue2)
  {
    MOZ_ASSERT(aCalcFunction == eCSSUnit_Calc_Times_R ||
               aCalcFunction == eCSSUnit_Calc_Divided,
               "unexpected unit");
    if (aCalcFunction == eCSSUnit_Calc_Divided) {
      aValue2 = 1.0f / aValue2;
    }
    return NSCoordSaturatingMultiply(aValue1, aValue2);
  }

  result_type
  MergeMinMax(nsCSSUnit aCalcFunction,
              result_type aValue1, result_type aValue2)
  {
    if (aCalcFunction == eCSSUnit_Calc_Min) {
      return std::min(aValue1, aValue2);
    }
    MOZ_ASSERT(aCalcFunction == eCSSUnit_Calc_Max, "unexpected unit");
    return std::max(aValue1, aValue2);
  }

  result_type
  MergeClamp(result_type aMin, result_type aCenter, result_type aMax)
  {
    return std::max(aMin, std::min(aCenter, aMax));
  }

  result_type
  MergeAbs(result_type aValue)
  {
    return aValue < 0 ? -aValue : aValue;
  }

  result_type
  MergeSign(result_type aValue)
  {
    return aValue > 0 ? 1 : (aValue < 0 ? -1 : 0);
  }

  result_type
  MergeRound(nsCSSUnit aCalcFunction, result_type aA, result_type aB)
  {
    if (aB == 0) {
      return 0;
    }
    double step = std::abs(double(aB));
    double q = double(aA) / step;
    double r;
    if (aCalcFunction == eCSSUnit_Calc_Round_Up) {
      r = std::ceil(q) * step;
    } else if (aCalcFunction == eCSSUnit_Calc_Round_Down) {
      r = std::floor(q) * step;
    } else if (aCalcFunction == eCSSUnit_Calc_Round_ToZero) {
      r = std::trunc(q) * step;
    } else {
      r = std::floor(q + 0.5) * step;
    }
    return NSToCoordRoundWithClamp(float(r));
  }

  result_type
  MergeModRem(nsCSSUnit aCalcFunction, result_type aA, result_type aB)
  {
    if (aB == 0) {
      return 0;
    }
    double a = double(aA);
    double b = double(aB);
    double r = (aCalcFunction == eCSSUnit_Calc_Mod)
                 ? (a - std::floor(a / b) * b)
                 : std::fmod(a, b);
    return NSToCoordRoundWithClamp(float(r));
  }

  template <typename ArrayT>
  result_type
  MergeHypot(const ArrayT& aValues)
  {
    double sumSq = 0.0;
    for (uint32_t i = 0; i < aValues.Length(); ++i) {
      double v = double(aValues[i]);
      sumSq += v * v;
    }
    return NSToCoordRoundWithClamp(float(std::sqrt(sumSq)));
  }

  result_type
  MergeAtan2(result_type aY, result_type aX)
  {
    return NSToCoordRoundWithClamp(
      float(std::atan2(double(aY), double(aX)) * (180.0 / M_PI)));
  }
};

struct BasicFloatCalcOps
{
  typedef float result_type;

  result_type
  MergeAdditive(nsCSSUnit aCalcFunction,
                result_type aValue1, result_type aValue2)
  {
    if (aCalcFunction == eCSSUnit_Calc_Plus) {
      return aValue1 + aValue2;
    }
    MOZ_ASSERT(aCalcFunction == eCSSUnit_Calc_Minus,
               "unexpected unit");
    return aValue1 - aValue2;
  }

  result_type
  MergeMultiplicativeL(nsCSSUnit aCalcFunction,
                       float aValue1, result_type aValue2)
  {
    MOZ_ASSERT(aCalcFunction == eCSSUnit_Calc_Times_L,
               "unexpected unit");
    return aValue1 * aValue2;
  }

  result_type
  MergeMultiplicativeR(nsCSSUnit aCalcFunction,
                       result_type aValue1, float aValue2)
  {
    if (aCalcFunction == eCSSUnit_Calc_Times_R) {
      return aValue1 * aValue2;
    }
    MOZ_ASSERT(aCalcFunction == eCSSUnit_Calc_Divided,
               "unexpected unit");
    return aValue1 / aValue2;
  }

  result_type
  MergeMinMax(nsCSSUnit aCalcFunction,
              result_type aValue1, result_type aValue2)
  {
    if (aCalcFunction == eCSSUnit_Calc_Min) {
      return std::min(aValue1, aValue2);
    }
    MOZ_ASSERT(aCalcFunction == eCSSUnit_Calc_Max, "unexpected unit");
    return std::max(aValue1, aValue2);
  }

  result_type
  MergeClamp(result_type aMin, result_type aCenter, result_type aMax)
  {
    if (std::isnan(aMin) || std::isnan(aCenter) || std::isnan(aMax)) {
      return std::numeric_limits<float>::quiet_NaN();
    }
    return std::max(aMin, std::min(aCenter, aMax));
  }

  result_type
  MergeAbs(result_type aValue)
  {
    return std::abs(aValue);
  }

  result_type
  MergeSign(result_type aValue)
  {
    if (std::isnan(aValue)) {
      return aValue;
    }
    if (aValue == 0.0f) {
      return aValue;
    }
    return aValue > 0.0f ? 1.0f : -1.0f;
  }

  result_type
  MergeRound(nsCSSUnit aCalcFunction, result_type aA, result_type aB)
  {
    if (std::isnan(aA) || std::isnan(aB) || aB == 0.0f ||
        (std::isinf(aA) && std::isinf(aB))) {
      return std::numeric_limits<float>::quiet_NaN();
    }
    if (std::isinf(aA)) {
      return aA;
    }
    if (std::isinf(aB)) {
      bool neg = std::signbit(aA);
      if (aCalcFunction == eCSSUnit_Calc_Round_Up) {
        if (aA > 0.0f) {
          return std::numeric_limits<float>::infinity();
        }
        return neg ? -0.0f : 0.0f;
      }
      if (aCalcFunction == eCSSUnit_Calc_Round_Down) {
        if (aA < 0.0f) {
          return -std::numeric_limits<float>::infinity();
        }
        return neg ? -0.0f : 0.0f;
      }
      return neg ? -0.0f : 0.0f;
    }
    double step = std::abs(double(aB));
    double q = double(aA) / step;
    double r;
    if (aCalcFunction == eCSSUnit_Calc_Round_Up) {
      r = std::ceil(q) * step;
    } else if (aCalcFunction == eCSSUnit_Calc_Round_Down) {
      r = std::floor(q) * step;
    } else if (aCalcFunction == eCSSUnit_Calc_Round_ToZero) {
      r = std::trunc(q) * step;
    } else {
      r = std::floor(q + 0.5) * step;
    }
    return float(r);
  }

  result_type
  MergeModRem(nsCSSUnit aCalcFunction, result_type aA, result_type aB)
  {
    if (std::isnan(aA) || std::isnan(aB) || aB == 0.0f || std::isinf(aA)) {
      return std::numeric_limits<float>::quiet_NaN();
    }
    if (std::isinf(aB)) {
      if (aCalcFunction == eCSSUnit_Calc_Mod &&
          (std::signbit(aA) != std::signbit(aB))) {
        return std::numeric_limits<float>::quiet_NaN();
      }
      return aA;
    }
    double a = double(aA);
    double b = double(aB);
    double r = (aCalcFunction == eCSSUnit_Calc_Mod)
                 ? (a - std::floor(a / b) * b)
                 : std::fmod(a, b);
    return float(r);
  }

  template <typename ArrayT>
  result_type
  MergeHypot(const ArrayT& aValues)
  {
    double sumSq = 0.0;
    for (uint32_t i = 0; i < aValues.Length(); ++i) {
      if (std::isnan(aValues[i])) {
        return std::numeric_limits<float>::quiet_NaN();
      }
      if (std::isinf(aValues[i])) {
        return std::numeric_limits<float>::infinity();
      }
      double v = double(aValues[i]);
      sumSq += v * v;
    }
    return float(std::sqrt(sumSq));
  }

  result_type
  MergeAtan2(result_type aY, result_type aX)
  {
    if (std::isnan(aY) || std::isnan(aX)) {
      return std::numeric_limits<float>::quiet_NaN();
    }
    return float(std::atan2(double(aY), double(aX)) * (180.0 / M_PI));
  }
};

/**
 * A ComputeNumber implementation for callers that can assume numbers
 * are already normalized (i.e., anything past the parser).
 */
struct NumbersAlreadyNormalizedOps : public CSSValueInputCalcOps
{
  float ComputeNumber(const nsCSSValue& aValue)
  {
    MOZ_ASSERT(aValue.GetUnit() == eCSSUnit_Number, "unexpected unit");
    return aValue.GetFloatValue();
  }
};

static inline bool
IsCalcAdditiveUnit(nsCSSUnit aUnit)
{
  return aUnit == eCSSUnit_Calc_Plus ||
         aUnit == eCSSUnit_Calc_Minus;
}

static inline bool
IsCalcMultiplicativeUnit(nsCSSUnit aUnit)
{
  return aUnit == eCSSUnit_Calc_Times_L ||
         aUnit == eCSSUnit_Calc_Times_R ||
         aUnit == eCSSUnit_Calc_Divided;
}

static inline bool
IsCalcMathFunctionUnit(nsCSSUnit aUnit)
{
  return aUnit >= eCSSUnit_Calc_Min && aUnit <= eCSSUnit_Calc_Atan2;
}

/**
 * SerializeCalc appends the serialization of aValue to a string.
 *
 * It is templatized over a CalcOps class that is expected to provide:
 *
 *   // input_type and input_array_type have a bunch of very specific
 *   // expectations (which happen to be met by two classes (nsCSSValue
 *   // and nsStyleCoord).  There must be methods (roughly):
 *   //   input_array_type* input_type::GetArrayValue();
 *   //   uint32_t input_array_type::Count() const;
 *   //   input_type& input_array_type::Item(uint32_t);
 *   typedef ... input_type;
 *   typedef ... input_array_type;
 *
 *   static nsCSSUnit GetUnit(const input_type& aValue);
 *
 *   void Append(const char* aString);
 *   void AppendLeafValue(const input_type& aValue);
 *   void AppendNumber(const input_type& aValue);
 *
 * Data structures given may or may not have a toplevel eCSSUnit_Calc
 * node representing a calc whose toplevel is not min() or max().
 */

template <class CalcOps>
static void
SerializeCalcInternal(const typename CalcOps::input_type& aValue, CalcOps &aOps);

// Serialize the toplevel value in a calc() tree.  See big comment
// above.
template <class CalcOps>
static void
SerializeCalc(const typename CalcOps::input_type& aValue, CalcOps &aOps)
{
  nsCSSUnit unit = CalcOps::GetUnit(aValue);
  if (unit == eCSSUnit_Calc) {
    const typename CalcOps::input_array_type *array = aValue.GetArrayValue();
    MOZ_ASSERT(array->Count() == 1, "unexpected length");
    nsCSSUnit childUnit = CalcOps::GetUnit(array->Item(0));
    if (IsCalcMathFunctionUnit(childUnit)) {
      SerializeCalcInternal(array->Item(0), aOps);
      return;
    }
  }

  aOps.Append("calc(");
  if (unit == eCSSUnit_Calc) {
    const typename CalcOps::input_array_type *array = aValue.GetArrayValue();
    MOZ_ASSERT(array->Count() == 1, "unexpected length");
    SerializeCalcInternal(array->Item(0), aOps);
  } else {
    SerializeCalcInternal(aValue, aOps);
  }
  aOps.Append(")");
}

// Serialize a non-toplevel value in a calc() tree.  See big comment
// above.
template <class CalcOps>
/* static */ void
SerializeCalcInternal(const typename CalcOps::input_type& aValue, CalcOps &aOps)
{
  nsCSSUnit unit = CalcOps::GetUnit(aValue);
  if (IsCalcAdditiveUnit(unit)) {
    const typename CalcOps::input_array_type *array = aValue.GetArrayValue();
    MOZ_ASSERT(array->Count() == 2, "unexpected length");

    SerializeCalcInternal(array->Item(0), aOps);

    if (eCSSUnit_Calc_Plus == unit) {
      aOps.Append(" + ");
    } else {
      MOZ_ASSERT(eCSSUnit_Calc_Minus == unit, "unexpected unit");
      aOps.Append(" - ");
    }

    bool needParens = IsCalcAdditiveUnit(CalcOps::GetUnit(array->Item(1)));
    if (needParens) {
      aOps.Append("(");
    }
    SerializeCalcInternal(array->Item(1), aOps);
    if (needParens) {
      aOps.Append(")");
    }
  } else if (IsCalcMultiplicativeUnit(unit)) {
    const typename CalcOps::input_array_type *array = aValue.GetArrayValue();
    MOZ_ASSERT(array->Count() == 2, "unexpected length");

    bool needParens = IsCalcAdditiveUnit(CalcOps::GetUnit(array->Item(0)));
    if (needParens) {
      aOps.Append("(");
    }
    SerializeCalcInternal(array->Item(0), aOps);
    if (needParens) {
      aOps.Append(")");
    }

    if (eCSSUnit_Calc_Times_L == unit || eCSSUnit_Calc_Times_R == unit) {
      aOps.Append(" * ");
    } else {
      MOZ_ASSERT(eCSSUnit_Calc_Divided == unit, "unexpected unit");
      aOps.Append(" / ");
    }

    nsCSSUnit subUnit = CalcOps::GetUnit(array->Item(1));
    needParens = IsCalcAdditiveUnit(subUnit) ||
                 IsCalcMultiplicativeUnit(subUnit);
    if (needParens) {
      aOps.Append("(");
    }
    SerializeCalcInternal(array->Item(1), aOps);
    if (needParens) {
      aOps.Append(")");
    }
  } else if (IsCalcMathFunctionUnit(unit)) {
    const typename CalcOps::input_array_type *array = aValue.GetArrayValue();
    if (unit == eCSSUnit_Calc_Min) {
      aOps.Append("min(");
    } else if (unit == eCSSUnit_Calc_Max) {
      aOps.Append("max(");
    } else if (unit == eCSSUnit_Calc_Clamp) {
      aOps.Append("clamp(");
    } else if (unit == eCSSUnit_Calc_Abs) {
      aOps.Append("abs(");
    } else if (unit == eCSSUnit_Calc_Sign) {
      aOps.Append("sign(");
    } else if (unit == eCSSUnit_Calc_Round_Nearest) {
      aOps.Append("round(");
    } else if (unit == eCSSUnit_Calc_Round_Up) {
      aOps.Append("round(up, ");
    } else if (unit == eCSSUnit_Calc_Round_Down) {
      aOps.Append("round(down, ");
    } else if (unit == eCSSUnit_Calc_Round_ToZero) {
      aOps.Append("round(to-zero, ");
    } else if (unit == eCSSUnit_Calc_Mod) {
      aOps.Append("mod(");
    } else if (unit == eCSSUnit_Calc_Rem) {
      aOps.Append("rem(");
    } else if (unit == eCSSUnit_Calc_Hypot) {
      aOps.Append("hypot(");
    } else {
      MOZ_ASSERT(unit == eCSSUnit_Calc_Atan2, "unexpected unit");
      aOps.Append("atan2(");
    }

    for (uint32_t i = 0; i < array->Count(); ++i) {
      if (i != 0) {
        aOps.Append(", ");
      }
      SerializeCalcInternal(array->Item(i), aOps);
    }
    aOps.Append(")");
  } else {
    aOps.AppendLeafValue(aValue);
  }
}

} // namespace css

} // namespace mozilla

#endif /* !defined(CSSCalc_h_) */
