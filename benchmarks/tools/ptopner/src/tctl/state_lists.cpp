#include "ptopner/tctl/state_lists.hpp"

#include <cstdlib>

namespace ptopner {

marking_to_marking* intersection_set(marking_to_marking* x, marking_to_marking* y) {
  marking_to_marking *X1, *X2, *X, *Y, *Z = NULL;
  for (X1 = x; X1 != NULL; X1 = X1->next) {
    for (X2 = y; X2 != NULL && X2->marking_num < X1->marking_num; X2 = X2->next)
      ;
    if (X2 != NULL && X2->marking_num == X1->marking_num) {
      X = (marking_to_marking*)malloc(sizeof(marking_to_marking));
      X->marking_num = X1->marking_num;
      X->next = NULL;
      if (Z == NULL)
        Y = Z = X;
      else {
        Y->next = X;
        Y = X;
      }
    }
  }
  return Z;
}

marking_to_marking* union_set(marking_to_marking* x, marking_to_marking* y) {
  marking_to_marking *X1, *X2, *X, *Y, *Z = NULL;
  for (X1 = x, X2 = y; X1 != NULL && X2 != NULL;) {
    if (X1->marking_num < X2->marking_num) {
      X = (marking_to_marking*)malloc(sizeof(marking_to_marking));
      X->marking_num = X1->marking_num;
      X->next = NULL;
      if (Z == NULL)
        Y = Z = X;
      else {
        Y->next = X;
        Y = X;
      }
      X1 = X1->next;
    } else if (X1->marking_num > X2->marking_num) {
      X = (marking_to_marking*)malloc(sizeof(marking_to_marking));
      X->marking_num = X2->marking_num;
      X->next = NULL;
      if (Z == NULL)
        Y = Z = X;
      else {
        Y->next = X;
        Y = X;
      }
      X2 = X2->next;
    } else {
      X = (marking_to_marking*)malloc(sizeof(marking_to_marking));
      X->marking_num = X1->marking_num;
      X->next = NULL;
      if (Z == NULL)
        Y = Z = X;
      else {
        Y->next = X;
        Y = X;
      }
      X1 = X1->next;
      X2 = X2->next;
    }
  }
  while (X1 != NULL) {
    X = (marking_to_marking*)malloc(sizeof(marking_to_marking));
    X->marking_num = X1->marking_num;
    X->next = NULL;
    if (Z == NULL)
      Y = Z = X;
    else {
      Y->next = X;
      Y = X;
    }
    X1 = X1->next;
  }
  while (X2 != NULL) {
    X = (marking_to_marking*)malloc(sizeof(marking_to_marking));
    X->marking_num = X2->marking_num;
    X->next = NULL;
    if (Z == NULL)
      Y = Z = X;
    else {
      Y->next = X;
      Y = X;
    }
    X2 = X2->next;
  }
  return Z;
}

marking_to_marking* complementary_set(marking_to_marking* x, marking_to_marking* y) {
  marking_to_marking *X1, *X2, *X, *Y, *Z = NULL;
  for (X1 = x; X1 != NULL; X1 = X1->next) {
    for (X2 = y; X2 != NULL && X2->marking_num < X1->marking_num; X2 = X2->next)
      ;
    if (X2 == NULL || X2->marking_num != X1->marking_num) {
      X = (marking_to_marking*)malloc(sizeof(marking_to_marking));
      X->marking_num = X1->marking_num;
      X->next = NULL;
      if (Z == NULL)
        Y = Z = X;
      else {
        Y->next = X;
        Y = X;
      }
    }
  }
  return Z;
}

}  // namespace ptopner
