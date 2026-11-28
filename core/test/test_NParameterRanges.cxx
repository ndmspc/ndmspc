#include <gtest/gtest.h>
#include <cmath>

#include "NParameterRanges.h"

namespace {
bool IsNaN(Double_t v)
{
  return std::isnan(v);
}
} // namespace

TEST(NParameterRangesTest, FirstValueSetsBothEnds)
{
  Ndmspc::NParameterRanges ranges;
  EXPECT_TRUE(ranges.Add("Yield", 42.0));
  EXPECT_TRUE(ranges.Has("Yield"));
  EXPECT_DOUBLE_EQ(ranges.GetMin("Yield"), 42.0);
  EXPECT_DOUBLE_EQ(ranges.GetMax("Yield"), 42.0);
  EXPECT_EQ(ranges.GetNParameters(), 1u);
}

TEST(NParameterRangesTest, ExtendsInBothDirections)
{
  Ndmspc::NParameterRanges ranges;
  ranges.Add("Yield", 10.0);
  ranges.Add("Yield", 30.0);
  EXPECT_DOUBLE_EQ(ranges.GetMin("Yield"), 10.0);
  EXPECT_DOUBLE_EQ(ranges.GetMax("Yield"), 30.0);

  ranges.Add("Yield", 5.0);
  EXPECT_DOUBLE_EQ(ranges.GetMin("Yield"), 5.0);
  EXPECT_DOUBLE_EQ(ranges.GetMax("Yield"), 30.0);

  ranges.Add("Yield", 50.0);
  EXPECT_DOUBLE_EQ(ranges.GetMin("Yield"), 5.0);
  EXPECT_DOUBLE_EQ(ranges.GetMax("Yield"), 50.0);
}

TEST(NParameterRangesTest, AValueInsideTheRangeChangesNothing)
{
  Ndmspc::NParameterRanges ranges;
  ranges.Add("Yield", 10.0);
  ranges.Add("Yield", 30.0);
  EXPECT_FALSE(ranges.Add("Yield", 20.0));
}

TEST(NParameterRangesTest, IgnoresNonFiniteValues)
{
  Ndmspc::NParameterRanges ranges;
  EXPECT_FALSE(ranges.Add("Yield", std::nan("")));
  EXPECT_FALSE(ranges.Add("Yield", std::numeric_limits<Double_t>::infinity()));
  EXPECT_FALSE(ranges.Has("Yield")) << "a non-finite value must not create a range";

  ranges.Add("Yield", 1.0);
  EXPECT_FALSE(ranges.Add("Yield", std::nan("")));
  EXPECT_DOUBLE_EQ(ranges.GetMin("Yield"), 1.0) << "a non-finite value must not move the range";
  EXPECT_DOUBLE_EQ(ranges.GetMax("Yield"), 1.0);
}

TEST(NParameterRangesTest, UnknownParameterReportsNoRange)
{
  Ndmspc::NParameterRanges ranges;
  EXPECT_FALSE(ranges.Has("Missing"));
  EXPECT_TRUE(IsNaN(ranges.GetMin("Missing")));
  EXPECT_TRUE(IsNaN(ranges.GetMax("Missing")));
}

TEST(NParameterRangesTest, MergeIsTheUnion)
{
  Ndmspc::NParameterRanges a;
  a.Add("Yield", 10.0);
  a.Add("Yield", 20.0);
  a.Add("Mean", 1.0);

  Ndmspc::NParameterRanges b;
  b.Add("Yield", 5.0);
  b.Add("Yield", 40.0);
  b.Add("Sigma", 0.5);

  EXPECT_TRUE(a.Merge(&b));
  EXPECT_DOUBLE_EQ(a.GetMin("Yield"), 5.0);
  EXPECT_DOUBLE_EQ(a.GetMax("Yield"), 40.0);
  EXPECT_DOUBLE_EQ(a.GetMin("Mean"), 1.0) << "only in a";
  EXPECT_DOUBLE_EQ(a.GetMax("Sigma"), 0.5) << "only in b";

  EXPECT_DOUBLE_EQ(b.GetMin("Yield"), 5.0) << "the source is left untouched";
  EXPECT_FALSE(b.Has("Mean"));
}

TEST(NParameterRangesTest, MergeWithNullIsHarmless)
{
  Ndmspc::NParameterRanges ranges;
  ranges.Add("Yield", 1.0);
  EXPECT_FALSE(ranges.Merge(nullptr));
  EXPECT_DOUBLE_EQ(ranges.GetMin("Yield"), 1.0);
}

TEST(NParameterRangesTest, CloneKeepsTheRanges)
{
  Ndmspc::NParameterRanges ranges;
  ranges.Add("Yield", 10.0);
  ranges.Add("Yield", 20.0);

  Ndmspc::NParameterRanges * copy = (Ndmspc::NParameterRanges *)ranges.Clone();
  ASSERT_NE(copy, nullptr);
  EXPECT_DOUBLE_EQ(copy->GetMin("Yield"), 10.0);
  EXPECT_DOUBLE_EQ(copy->GetMax("Yield"), 20.0);
  delete copy;
}

TEST(NParameterRangesTest, ClearRangesDropsEverything)
{
  Ndmspc::NParameterRanges ranges;
  ranges.Add("Yield", 1.0);
  ranges.ClearRanges();
  EXPECT_EQ(ranges.GetNParameters(), 0u);
  EXPECT_FALSE(ranges.Has("Yield"));
}

int main(int argc, char ** argv)
{
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
