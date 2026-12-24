#include <gtest/gtest.h>

#include <string>

#include "CatalogFrame.h"

using DeviceTwin::CatalogChunkBuilder;

TEST(CatalogFrame, BuildsEscapedJson) {
  char buf[512];
  CatalogChunkBuilder chunk(buf, sizeof(buf), "dev-1", 0, 1);
  EXPECT_TRUE(chunk.add("/b/\"x\".epub", "三体", "刘慈欣"));
  const size_t n = chunk.finish();
  ASSERT_GT(n, 0u);
  EXPECT_EQ(std::string(buf, n),
            "{\"protocol_version\":2,\"type\":\"catalog.chunk\",\"device_id\":\"dev-1\",\"offset\":0,\"total\":1,"
            "\"books\":[{\"path\":\"/b/\\\"x\\\".epub\",\"title\":\"三体\",\"author\":\"刘慈欣\"}]}");
}

TEST(CatalogFrame, FullFrameStaysValid) {
  char buf[256];
  CatalogChunkBuilder chunk(buf, sizeof(buf), "dev-1", 0, 10);
  int added = 0;
  while (added < 10 && chunk.add("/books/abcdefghij.epub", "abcdefghij", "")) ++added;
  EXPECT_GT(added, 0);
  EXPECT_LT(added, 10);
  const size_t n = chunk.finish();
  ASSERT_GT(n, 0u);
  EXPECT_EQ(std::string(buf + n - 3, 3), "}]}");
}
