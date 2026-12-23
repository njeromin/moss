/* Checks every rule of the tree after each of many random changes. Run from the
 repository root:
 cc -std=c11 -g -O1 -Wall -Wextra -Werror \
 -fsanitize=undefined -fsanitize-undefined-trap-on-error \
 -Icommon/include tests/common/rbtree_test.c common/rbtree.c \
 -o /tmp/rbtree_test && /tmp/rbtree_test
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <common/rbtree.h>

#define KEYS 512

// Each records the largest value and the number of nodes in its subtree.
struct item {
  struct rb_node node;
  bool present;
  int value;
  int largest;
  int count;
};

static struct item items[KEYS];

static void summarise(const struct rb_node* node, int* largest, int* count) {
  const struct item* item = (const struct item*)node;
  *largest = item->value;
  *count = 1;
  for (int side = 0; side < 2; ++side) {
    const struct item* child = (const struct item*)node->child[side];
    if (child != NULL) {
      *largest = child->largest > *largest ? child->largest : *largest;
      *count += child->count;
    }
  }
}

static void update(struct rb_node* node) {
  struct item* item = (struct item*)node;
  summarise(node, &item->largest, &item->count);
}

// Returns the number of black nodes on each path down from a node.
static int check(const struct rb_node* node, const struct rb_node* parent,
                 bool summaries) {
  if (node == NULL) {
    return 0;
  }
  assert(node->parent == parent);
  assert(!node->red || (parent != NULL && !parent->red));
  int left = check(node->child[0], node, summaries);
  assert(left == check(node->child[1], node, summaries));
  if (summaries) {
    int largest;
    int count;
    summarise(node, &largest, &count);
    assert(((const struct item*)node)->largest == largest);
    assert(((const struct item*)node)->count == count);
  }
  return left + !node->red;
}

static void check_all(const struct rb_tree* tree) {
  check(tree->root, NULL, tree->update != NULL);
  // Stepping through it finds exactly what is present, in order.
  const struct rb_node* node = rb_first(tree);
  const struct rb_node* last = NULL;
  for (uintptr_t key = 0; key < KEYS; ++key) {
    if (items[key].present) {
      assert(node == &items[key].node);
      last = node;
      node = rb_next(node);
    }
    assert(rb_find(tree, key) ==
           (items[key].present ? &items[key].node : NULL));
    assert(rb_find_last(tree, key) == last);
  }
  assert(node == NULL && rb_find_last(tree, UINTPTR_MAX) == last);
}

static void insert(struct rb_tree* tree, size_t key) {
  // Nothing may depend on what was there before.
  memset(&items[key].node, 0xa5, sizeof(items[key].node));
  items[key].node.key = key;
  items[key].present = true;
  items[key].value = rand() % 1000;
  rb_insert(tree, &items[key].node);
}

static void remove_key(struct rb_tree* tree, size_t key) {
  rb_remove(tree, &items[key].node);
  items[key].present = false;
}

static void test_random(struct rb_tree* tree, size_t keys, int rounds) {
  for (int i = 0; i < rounds; ++i) {
    size_t key = (size_t)rand() % keys;
    // Alternate between mostly growing and mostly shrinking.
    bool grow = i / 1000 % 2 == 0;
    if (items[key].present && (!grow || rand() % 4 == 0)) {
      remove_key(tree, key);
    } else if (!items[key].present && (grow || rand() % 4 == 0)) {
      insert(tree, key);
    } else if (items[key].present) {
      items[key].value = rand() % 1000;
      rb_changed(tree, &items[key].node);
    }
    check_all(tree);
  }
  for (size_t key = 0; key < keys; ++key) {
    if (items[key].present) {
      remove_key(tree, key);
      check_all(tree);
    }
  }
  assert(tree->root == NULL && rb_first(tree) == NULL);
}

// The order in which mappings are usually made and removed.
static void test_sequences(struct rb_tree* tree) {
  for (int pattern = 0; pattern < 4; ++pattern) {
    for (size_t i = 0; i < KEYS; ++i) {
      insert(tree, pattern & 1 ? KEYS - 1 - i : i);
      check_all(tree);
    }
    for (size_t i = 0; i < KEYS; ++i) {
      remove_key(tree, pattern & 2 ? KEYS - 1 - i : i);
      check_all(tree);
    }
  }
}

int main(void) {
  struct rb_tree trees[] = {{.update = update}, {.update = NULL}};
  for (int i = 0; i < 2; ++i) {
    test_sequences(&trees[i]);
    test_random(&trees[i], 6, 100000);
    test_random(&trees[i], 40, 100000);
    test_random(&trees[i], KEYS, 40000);
  }
  printf("Red-black tree tests passed.\n");
  return 0;
}
