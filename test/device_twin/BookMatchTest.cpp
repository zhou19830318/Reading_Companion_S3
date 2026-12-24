#include <gtest/gtest.h>

#include "BookMatch.h"

using BookMatch::kNoMatch;
using BookMatch::normalize;
using BookMatch::rank;

static int r(const char* q, const char* c) { return rank(normalize(q), normalize(c)); }

TEST(BookMatch, IgnoresPunctuationWidthAndParticle) {
  EXPECT_EQ(r("三体。", "《三体》"), 0);
  EXPECT_EQ(r("ＡＢＣ１２", "abc 12"), 0);
  EXPECT_EQ(r("余华的活着", "余华 - 活着"), 0);
}

TEST(BookMatch, ExactBeatsSeriesAndShorterSeriesWins) {
  EXPECT_LT(r("三体", "三体"), r("三体", "三体II黑暗森林"));
  EXPECT_LT(r("三体", "三体全集"), r("三体", "三体II黑暗森林"));
}

TEST(BookMatch, NoByteLevelOrOneCharacterFalsePositives) {
  EXPECT_EQ(r("三体", "三国演义与身体训练"), kNoMatch);  // two-character queries never use subsequence
  EXPECT_EQ(r("上次看的书第1章", "1"), kNoMatch);
  EXPECT_EQ(r("西游记", "红楼梦"), kNoMatch);
}

TEST(BookMatch, MusicQueriesIgnoreAsrEmojiAndArtistPrefixes) {
  EXPECT_LT(r("邓紫棋的泡沫😔", "G.E.M. 邓紫棋 - 泡沫"), r("邓紫棋的泡沫😔", "天气之子"));
  EXPECT_LT(r("泡沫😔", "邓紫棋 - 泡沫"), r("泡沫😔", "泡沫 (Live)"));
  EXPECT_LT(r("邓紫棋的泡沫", "G.E.M. 邓紫棋 - 泡沫"), r("邓紫棋的泡沫", "泡沫 (Live)"));
}
