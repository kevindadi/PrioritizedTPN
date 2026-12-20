#include "ptopner/tctl/sat.hpp"

#include <cstdlib>
#include <cstring>

#include "ptopner/tctl/state_lists.hpp"
#include "ptopner/state.hpp"

namespace ptopner {

marking_to_marking* Sat(marking_to_marking* m, formula* phi) {

  if (strcmp(phi->operators, "true") == 0) return m;         // 0.true
  if (phi->operators[0] == 'p' || phi->operators[0] == 'c')  // 1.pi or ci
  {
    marking_to_marking *X1, *X2, *Y, *Z = NULL;
    int i;
    for (X1 = m; X1 != NULL; X1 = X1->next) {
      for (i = 0; markings[X1->marking_num].place[i] != -1 &&
                  strcmp(p[markings[X1->marking_num].place[i]].name,
                         phi->operators) != 0;
           i++);
      if (markings[X1->marking_num].place[i] != -1) {
        X2 = (marking_to_marking *)malloc(sizeof(marking_to_marking));
        X2->marking_num = X1->marking_num;
        X2->next = NULL;
        if (Z == NULL)
          Y = Z = X2;
        else {
          Y->next = X2;
          Y = X2;
        }
      }
    }
    return Z;
  }

  if (phi->operators[0] == 't')  // 1.ti
  {
    marking_to_marking *X1, *X2, *Y, *Z = NULL;
    int i, j;
    for (X1 = m; X1 != NULL; X1 = X1->next) {
      for (i = 0; markings[X1->marking_num].enable_t[i] != -1 &&
                  strcmp(t[markings[X1->marking_num].enable_t[i]].name,
                         phi->operators) != 0;
           i++);
      if (markings[X1->marking_num].enable_t[i] != -1 &&
          t[markings[X1->marking_num].enable_t[i]].time -
                  markings[X1->marking_num].h[i] <=
              phi->time) {
        for (j = 0; one_marking[X1->marking_num].next[j] != -1; j++)
          if (t[markings[X1->marking_num].enable_t[i]].time -
                  markings[X1->marking_num].h[i] +
                  one_marking[X1->marking_num].time[j] >=
              phi->time) {
            X2 = (marking_to_marking *)malloc(sizeof(marking_to_marking));
            X2->marking_num = X1->marking_num;
            X2->next = NULL;
            if (Z == NULL)
              Y = Z = X2;
            else {
              Y->next = X2;
              Y = X2;
            }
            break;
          }
      }
    }
    return Z;
  }

  if (strcmp(phi->operators, "and") == 0)  // 2.and
  {
    marking_to_marking *m1, *m2, *Z;
    m1 = Sat(m, phi->former);
    m2 = Sat(m, phi->latter);
    Z = intersection_set(m1, m2);
    return Z;
  }
  if (strcmp(phi->operators, "or") == 0)  // 3.or
  {
    marking_to_marking *m1, *m2, *Z;
    m1 = Sat(m, phi->former);
    m2 = Sat(m, phi->latter);
    Z = union_set(m1, m2);
    return Z;
  }
  if (strcmp(phi->operators, "not") == 0)  // 4.not
  {
    marking_to_marking *m1, *Z;
    m1 = Sat(m, phi->latter);
    Z = complementary_set(m, m1);
    return Z;
  }
  if (strcmp(phi->operators, "Rarrow") == 0)  // 4.not
  {
    marking_to_marking *m1, *m2, *Z;
    m1 = Sat(m, phi->former);
    Z = complementary_set(m, m1);
    m2 = Sat(m, phi->latter);
    return union_set(Z, m2);
  }

  if (strcmp(phi->operators, "EU") == 0 &&
      strcmp(phi->math, "0") == 0)  // 5.EU???????????
  {
    marking_to_marking *a = Sat(m, phi->latter), *b = NULL, *c,
                       *d = Sat(m, phi->former), *X, *Y, *Z, *X1, *X2;
    int i;
    while (1)  // a==b??????
    {
      for (X1 = a, X2 = b;
           X1 != NULL && X2 != NULL && X1->marking_num == X2->marking_num;
           X1 = X1->next, X2 = X2->next);
      if (X1 == NULL && X2 == NULL) break;
      X1 = b;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???b?????????
      b = a;
      Z = NULL;
      for (X1 = d; X1 != NULL; X1 = X1->next) {
        for (i = 0; one_marking[X1->marking_num].next[i] != -1; i++) {
          for (X2 = a; X2 != NULL &&
                       X2->marking_num < one_marking[X1->marking_num].next[i];
               X2 = X2->next);
          if (X2 != NULL &&
              X2->marking_num == one_marking[X1->marking_num].next[i]) {
            X = (marking_to_marking *)malloc(sizeof(marking_to_marking));
            X->marking_num = X1->marking_num;
            X->next = NULL;
            if (Z == NULL)
              Y = Z = X;
            else {
              Y->next = X;
              Y = X;
            }
            break;
          }
        }
      }
      c = Z;
      a = union_set(a, c);
      X1 = c;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???c?????????
    }
    return a;
  }
  if (strcmp(phi->operators, "AU") == 0 &&
      strcmp(phi->math, "0") == 0)  // 6.AU???????????
  {
    marking_to_marking *a = Sat(m, phi->latter), *b = NULL, *c,
                       *d = Sat(m, phi->former), *X, *Y, *Z, *X1, *X2;
    int i;
    while (1)  // a==b??????
    {
      for (X1 = a, X2 = b;
           X1 != NULL && X2 != NULL && X1->marking_num == X2->marking_num;
           X1 = X1->next, X2 = X2->next);
      if (X1 == NULL && X2 == NULL) break;
      X1 = b;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???b?????????
      b = a;
      Z = NULL;
      for (X1 = d; X1 != NULL; X1 = X1->next) {
        for (i = 0; one_marking[X1->marking_num].next[i] != -1; i++) {
          for (X2 = a; X2 != NULL &&
                       X2->marking_num < one_marking[X1->marking_num].next[i];
               X2 = X2->next);
          if (X2 == NULL ||
              X2->marking_num > one_marking[X1->marking_num].next[i])
            break;
        }
        if (i > 0 && one_marking[X1->marking_num].next[i] == -1) {
          X = (marking_to_marking *)malloc(sizeof(marking_to_marking));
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
      c = Z;
      a = union_set(a, c);
      X1 = c;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???c?????????
    }
    return a;
  }
  if (strcmp(phi->operators, "EU") == 0 &&
      strcmp(phi->math, "0") != 0)  // 7.EU???????????
  {
    marking_to_marking *a = Sat(m, phi->latter), *b = NULL, *c,
                       *d = Sat(m, phi->former), *X, *Y, *Z, *X1, *X2;
    int i, flag, limit_num = phi->time;
    memcpy(min_TCTL_time, initial_TCTL_time, sizeof(initial_TCTL_time));
    memcpy(max_TCTL_time, initial_TCTL_time, sizeof(initial_TCTL_time));
    for (X1 = a; X1 != NULL; X1 = X1->next)
      min_TCTL_time[X1->marking_num] = max_TCTL_time[X1->marking_num] = 0;
    while (1)  // a==b??????
    {
      for (X1 = a, X2 = b;
           X1 != NULL && X2 != NULL && X1->marking_num == X2->marking_num;
           X1 = X1->next, X2 = X2->next);
      if (X1 == NULL && X2 == NULL) break;
      X1 = b;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???b?????????
      b = a;
      Z = NULL;
      for (X1 = d; X1 != NULL; X1 = X1->next) {
        flag = 0;
        for (i = 0; one_marking[X1->marking_num].next[i] != -1; i++) {
          for (X2 = a; X2 != NULL &&
                       X2->marking_num < one_marking[X1->marking_num].next[i];
               X2 = X2->next);
          if (X2 != NULL &&
              X2->marking_num == one_marking[X1->marking_num].next[i]) {
            if (min_TCTL_time[X1->marking_num] == -1) {
              min_TCTL_time[X1->marking_num] =
                  min_TCTL_time[one_marking[X1->marking_num].next[i]] +
                  one_marking[X1->marking_num].time[i];
              max_TCTL_time[X1->marking_num] =
                  max_TCTL_time[one_marking[X1->marking_num].next[i]] +
                  one_marking[X1->marking_num].time[i];
            } else if (max_TCTL_time[X1->marking_num] != 0) {
              if (min_TCTL_time[X1->marking_num] >
                  min_TCTL_time[one_marking[X1->marking_num].next[i]] +
                      one_marking[X1->marking_num].time[i])
                min_TCTL_time[X1->marking_num] =
                    min_TCTL_time[one_marking[X1->marking_num].next[i]] +
                    one_marking[X1->marking_num].time[i];
              if (max_TCTL_time[X1->marking_num] <
                  max_TCTL_time[one_marking[X1->marking_num].next[i]] +
                      one_marking[X1->marking_num].time[i])
                max_TCTL_time[X1->marking_num] =
                    max_TCTL_time[one_marking[X1->marking_num].next[i]] +
                    one_marking[X1->marking_num].time[i];
            }
            if (flag == 0) {
              flag = 1;
              X = (marking_to_marking *)malloc(sizeof(marking_to_marking));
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
        }
      }
      c = Z;
      a = union_set(a, c);
      X1 = c;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???c?????????
    }
    Z = NULL;
    if (strcmp(phi->math, "<=") == 0) {
      for (X1 = a; X1 != NULL; X1 = X1->next) {
        if (min_TCTL_time[X1->marking_num] <= limit_num) {
          X = (marking_to_marking *)malloc(sizeof(marking_to_marking));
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
      X1 = a;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???a?????????
      return Z;
    }
    if (strcmp(phi->math, "<") == 0) {
      for (X1 = a; X1 != NULL; X1 = X1->next) {
        if (min_TCTL_time[X1->marking_num] < limit_num) {
          X = (marking_to_marking *)malloc(sizeof(marking_to_marking));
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
      X1 = a;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???a?????????
      return Z;
    }
    if (strcmp(phi->math, ">=") == 0) {
      for (X1 = a; X1 != NULL; X1 = X1->next) {
        if (max_TCTL_time[X1->marking_num] >= limit_num) {
          X = (marking_to_marking *)malloc(sizeof(marking_to_marking));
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
      X1 = a;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???a?????????
      return Z;
    }
    if (strcmp(phi->math, ">") == 0) {
      for (X1 = a; X1 != NULL; X1 = X1->next) {
        if (max_TCTL_time[X1->marking_num] > limit_num) {
          X = (marking_to_marking *)malloc(sizeof(marking_to_marking));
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
      X1 = a;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???a?????????
      return Z;
    }
  }
  if (strcmp(phi->operators, "AU") == 0 &&
      strcmp(phi->math, "0") != 0)  // 8.AU???????????
  {
    marking_to_marking *a = Sat(m, phi->latter), *b = NULL, *c,
                       *d = Sat(m, phi->former), *X, *Y, *Z, *X1, *X2;
    int i, limit_num = phi->time;
    memcpy(min_TCTL_time, initial_TCTL_time, sizeof(initial_TCTL_time));
    memcpy(max_TCTL_time, initial_TCTL_time, sizeof(initial_TCTL_time));
    for (X1 = a; X1 != NULL; X1 = X1->next)
      min_TCTL_time[X1->marking_num] = max_TCTL_time[X1->marking_num] = 0;
    while (1)  // a==b??????
    {
      for (X1 = a, X2 = b;
           X1 != NULL && X2 != NULL && X1->marking_num == X2->marking_num;
           X1 = X1->next, X2 = X2->next);
      if (X1 == NULL && X2 == NULL) break;
      X1 = b;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???b?????????
      b = a;
      Z = NULL;
      for (X1 = d; X1 != NULL; X1 = X1->next) {
        for (i = 0; one_marking[X1->marking_num].next[i] != -1; i++) {
          for (X2 = a; X2 != NULL &&
                       X2->marking_num < one_marking[X1->marking_num].next[i];
               X2 = X2->next);
          if (X2 == NULL ||
              X2->marking_num > one_marking[X1->marking_num].next[i])
            break;
        }
        if (i > 0 && one_marking[X1->marking_num].next[i] == -1) {
          for (i = 0; one_marking[X1->marking_num].next[i] != -1; i++) {
            if (min_TCTL_time[X1->marking_num] == -1) {
              min_TCTL_time[X1->marking_num] =
                  min_TCTL_time[one_marking[X1->marking_num].next[i]] +
                  one_marking[X1->marking_num].time[i];
              max_TCTL_time[X1->marking_num] =
                  max_TCTL_time[one_marking[X1->marking_num].next[i]] +
                  one_marking[X1->marking_num].time[i];
            } else if (max_TCTL_time[X1->marking_num] != 0) {
              if (min_TCTL_time[X1->marking_num] >
                  min_TCTL_time[one_marking[X1->marking_num].next[i]] +
                      one_marking[X1->marking_num].time[i])
                min_TCTL_time[X1->marking_num] =
                    min_TCTL_time[one_marking[X1->marking_num].next[i]] +
                    one_marking[X1->marking_num].time[i];
              if (max_TCTL_time[X1->marking_num] <
                  max_TCTL_time[one_marking[X1->marking_num].next[i]] +
                      one_marking[X1->marking_num].time[i])
                max_TCTL_time[X1->marking_num] =
                    max_TCTL_time[one_marking[X1->marking_num].next[i]] +
                    one_marking[X1->marking_num].time[i];
            }
          }
          X = (marking_to_marking *)malloc(sizeof(marking_to_marking));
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
      c = Z;
      a = union_set(a, c);
      X1 = c;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???c?????????
    }
    Z = NULL;
    if (strcmp(phi->math, "<=") == 0) {
      for (X1 = a; X1 != NULL; X1 = X1->next) {
        if (max_TCTL_time[X1->marking_num] <= limit_num) {
          X = (marking_to_marking *)malloc(sizeof(marking_to_marking));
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
      X1 = a;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???a?????????
      return Z;
    }
    if (strcmp(phi->math, "<") == 0) {
      for (X1 = a; X1 != NULL; X1 = X1->next) {
        if (max_TCTL_time[X1->marking_num] < limit_num) {
          X = (marking_to_marking *)malloc(sizeof(marking_to_marking));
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
      X1 = a;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???a?????????
      return Z;
    }
    if (strcmp(phi->math, ">=") == 0) {
      for (X1 = a; X1 != NULL; X1 = X1->next) {
        if (min_TCTL_time[X1->marking_num] >= limit_num) {
          X = (marking_to_marking *)malloc(sizeof(marking_to_marking));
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
      X1 = a;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???a?????????
      return Z;
    }
    if (strcmp(phi->math, ">") == 0) {
      for (X1 = a; X1 != NULL; X1 = X1->next) {
        if (min_TCTL_time[X1->marking_num] > limit_num) {
          X = (marking_to_marking *)malloc(sizeof(marking_to_marking));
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
      X1 = a;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???a?????????
      return Z;
    }
  }
  if (strcmp(phi->operators, "AG") == 0) {
    marking_to_marking *a = Sat(m, phi->latter), *b = NULL, *c, *d = m, *X, *Y,
                       *Z, *X1, *X2;
    a = complementary_set(m, a);
    int i;
    while (1)  // a==b??????
    {
      for (X1 = a, X2 = b;
           X1 != NULL && X2 != NULL && X1->marking_num == X2->marking_num;
           X1 = X1->next, X2 = X2->next);
      if (X1 == NULL && X2 == NULL) break;
      X1 = b;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???b?????????
      b = a;
      Z = NULL;
      for (X1 = d; X1 != NULL; X1 = X1->next) {
        for (i = 0; one_marking[X1->marking_num].next[i] != -1; i++) {
          for (X2 = a; X2 != NULL &&
                       X2->marking_num < one_marking[X1->marking_num].next[i];
               X2 = X2->next);
          if (X2 != NULL &&
              X2->marking_num == one_marking[X1->marking_num].next[i]) {
            X = (marking_to_marking *)malloc(sizeof(marking_to_marking));
            X->marking_num = X1->marking_num;
            X->next = NULL;
            if (Z == NULL)
              Y = Z = X;
            else {
              Y->next = X;
              Y = X;
            }
            break;
          }
        }
      }
      c = Z;
      a = union_set(a, c);
      X1 = c;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???c?????????
    }
    return complementary_set(m, a);
  }
  if (strcmp(phi->operators, "EF") == 0 &&
      strcmp(phi->math, "0") == 0)  // 5.EF???????????
  {
    marking_to_marking *a = Sat(m, phi->latter), *b = NULL, *c, *d = m, *X, *Y,
                       *Z, *X1, *X2;
    int i;
    while (1)  // a==b??????
    {
      for (X1 = a, X2 = b;
           X1 != NULL && X2 != NULL && X1->marking_num == X2->marking_num;
           X1 = X1->next, X2 = X2->next);
      if (X1 == NULL && X2 == NULL) break;
      X1 = b;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???b?????????
      b = a;
      Z = NULL;
      for (X1 = d; X1 != NULL; X1 = X1->next) {
        for (i = 0; one_marking[X1->marking_num].next[i] != -1; i++) {
          for (X2 = a; X2 != NULL &&
                       X2->marking_num < one_marking[X1->marking_num].next[i];
               X2 = X2->next);
          if (X2 != NULL &&
              X2->marking_num == one_marking[X1->marking_num].next[i]) {
            X = (marking_to_marking *)malloc(sizeof(marking_to_marking));
            X->marking_num = X1->marking_num;
            X->next = NULL;
            if (Z == NULL)
              Y = Z = X;
            else {
              Y->next = X;
              Y = X;
            }
            break;
          }
        }
      }
      c = Z;
      a = union_set(a, c);
      X1 = c;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???c?????????
    }
    return a;
  }
  if (strcmp(phi->operators, "AF") == 0 &&
      strcmp(phi->math, "0") == 0)  // 6.AF???????????
  {
    marking_to_marking *a = Sat(m, phi->latter), *b = NULL, *c, *d = m, *X, *Y,
                       *Z, *X1, *X2;
    int i;
    while (1)  // a==b??????
    {
      for (X1 = a, X2 = b;
           X1 != NULL && X2 != NULL && X1->marking_num == X2->marking_num;
           X1 = X1->next, X2 = X2->next);
      if (X1 == NULL && X2 == NULL) break;
      X1 = b;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???b?????????
      b = a;
      Z = NULL;
      for (X1 = d; X1 != NULL; X1 = X1->next) {
        for (i = 0; one_marking[X1->marking_num].next[i] != -1; i++) {
          for (X2 = a; X2 != NULL &&
                       X2->marking_num < one_marking[X1->marking_num].next[i];
               X2 = X2->next);
          if (X2 == NULL ||
              X2->marking_num > one_marking[X1->marking_num].next[i])
            break;
        }
        if (i > 0 && one_marking[X1->marking_num].next[i] == -1) {
          X = (marking_to_marking *)malloc(sizeof(marking_to_marking));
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
      c = Z;
      a = union_set(a, c);
      X1 = c;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???c?????????
    }
    return a;
  }
  if (strcmp(phi->operators, "EF") == 0 &&
      strcmp(phi->math, "0") != 0)  // 7.EF???????????
  {
    marking_to_marking *a = Sat(m, phi->latter), *b = NULL, *c, *d = m, *X, *Y,
                       *Z, *X1, *X2;
    int i, flag, limit_num = phi->time;
    memcpy(min_TCTL_time, initial_TCTL_time, sizeof(initial_TCTL_time));
    memcpy(max_TCTL_time, initial_TCTL_time, sizeof(initial_TCTL_time));
    for (X1 = a; X1 != NULL; X1 = X1->next)
      min_TCTL_time[X1->marking_num] = max_TCTL_time[X1->marking_num] = 0;
    while (1)  // a==b??????
    {
      for (X1 = a, X2 = b;
           X1 != NULL && X2 != NULL && X1->marking_num == X2->marking_num;
           X1 = X1->next, X2 = X2->next);
      if (X1 == NULL && X2 == NULL) break;
      X1 = b;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???b?????????
      b = a;
      Z = NULL;
      for (X1 = d; X1 != NULL; X1 = X1->next) {
        flag = 0;
        for (i = 0; one_marking[X1->marking_num].next[i] != -1; i++) {
          for (X2 = a; X2 != NULL &&
                       X2->marking_num < one_marking[X1->marking_num].next[i];
               X2 = X2->next);
          if (X2 != NULL &&
              X2->marking_num == one_marking[X1->marking_num].next[i]) {
            if (min_TCTL_time[X1->marking_num] == -1) {
              min_TCTL_time[X1->marking_num] =
                  min_TCTL_time[one_marking[X1->marking_num].next[i]] +
                  one_marking[X1->marking_num].time[i];
              max_TCTL_time[X1->marking_num] =
                  max_TCTL_time[one_marking[X1->marking_num].next[i]] +
                  one_marking[X1->marking_num].time[i];
            } else if (max_TCTL_time[X1->marking_num] != 0) {
              if (min_TCTL_time[X1->marking_num] >
                  min_TCTL_time[one_marking[X1->marking_num].next[i]] +
                      one_marking[X1->marking_num].time[i])
                min_TCTL_time[X1->marking_num] =
                    min_TCTL_time[one_marking[X1->marking_num].next[i]] +
                    one_marking[X1->marking_num].time[i];
              if (max_TCTL_time[X1->marking_num] <
                  max_TCTL_time[one_marking[X1->marking_num].next[i]] +
                      one_marking[X1->marking_num].time[i])
                max_TCTL_time[X1->marking_num] =
                    max_TCTL_time[one_marking[X1->marking_num].next[i]] +
                    one_marking[X1->marking_num].time[i];
            }
            if (flag == 0) {
              flag = 1;
              X = (marking_to_marking *)malloc(sizeof(marking_to_marking));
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
        }
      }
      c = Z;
      a = union_set(a, c);
      X1 = c;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???c?????????
    }
    Z = NULL;
    if (strcmp(phi->math, "<=") == 0) {
      for (X1 = a; X1 != NULL; X1 = X1->next) {
        if (min_TCTL_time[X1->marking_num] <= limit_num) {
          X = (marking_to_marking *)malloc(sizeof(marking_to_marking));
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
      X1 = a;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???a?????????
      return Z;
    }
    if (strcmp(phi->math, "<") == 0) {
      for (X1 = a; X1 != NULL; X1 = X1->next) {
        if (min_TCTL_time[X1->marking_num] < limit_num) {
          X = (marking_to_marking *)malloc(sizeof(marking_to_marking));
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
      X1 = a;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???a?????????
      return Z;
    }
    if (strcmp(phi->math, ">=") == 0) {
      for (X1 = a; X1 != NULL; X1 = X1->next) {
        if (max_TCTL_time[X1->marking_num] >= limit_num) {
          X = (marking_to_marking *)malloc(sizeof(marking_to_marking));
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
      X1 = a;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???a?????????
      return Z;
    }
    if (strcmp(phi->math, ">") == 0) {
      for (X1 = a; X1 != NULL; X1 = X1->next) {
        if (max_TCTL_time[X1->marking_num] > limit_num) {
          X = (marking_to_marking *)malloc(sizeof(marking_to_marking));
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
      X1 = a;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???a?????????
      return Z;
    }
  }
  if (strcmp(phi->operators, "AF") == 0 &&
      strcmp(phi->math, "0") != 0)  // 8.AF???????????
  {
    marking_to_marking *a = Sat(m, phi->latter), *b = NULL, *c, *d = m, *X, *Y,
                       *Z, *X1, *X2;
    int i, limit_num = phi->time;
    memcpy(min_TCTL_time, initial_TCTL_time, sizeof(initial_TCTL_time));
    memcpy(max_TCTL_time, initial_TCTL_time, sizeof(initial_TCTL_time));
    for (X1 = a; X1 != NULL; X1 = X1->next)
      min_TCTL_time[X1->marking_num] = max_TCTL_time[X1->marking_num] = 0;
    while (1)  // a==b??????
    {
      for (X1 = a, X2 = b;
           X1 != NULL && X2 != NULL && X1->marking_num == X2->marking_num;
           X1 = X1->next, X2 = X2->next);
      if (X1 == NULL && X2 == NULL) break;
      X1 = b;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???b?????????
      b = a;
      Z = NULL;
      for (X1 = d; X1 != NULL; X1 = X1->next) {
        for (i = 0; one_marking[X1->marking_num].next[i] != -1; i++) {
          for (X2 = a; X2 != NULL &&
                       X2->marking_num < one_marking[X1->marking_num].next[i];
               X2 = X2->next);
          if (X2 == NULL ||
              X2->marking_num > one_marking[X1->marking_num].next[i])
            break;
        }
        if (i > 0 && one_marking[X1->marking_num].next[i] == -1) {
          for (i = 0; one_marking[X1->marking_num].next[i] != -1; i++) {
            if (min_TCTL_time[X1->marking_num] == -1) {
              min_TCTL_time[X1->marking_num] =
                  min_TCTL_time[one_marking[X1->marking_num].next[i]] +
                  one_marking[X1->marking_num].time[i];
              max_TCTL_time[X1->marking_num] =
                  max_TCTL_time[one_marking[X1->marking_num].next[i]] +
                  one_marking[X1->marking_num].time[i];
            } else if (max_TCTL_time[X1->marking_num] != 0) {
              if (min_TCTL_time[X1->marking_num] >
                  min_TCTL_time[one_marking[X1->marking_num].next[i]] +
                      one_marking[X1->marking_num].time[i])
                min_TCTL_time[X1->marking_num] =
                    min_TCTL_time[one_marking[X1->marking_num].next[i]] +
                    one_marking[X1->marking_num].time[i];
              if (max_TCTL_time[X1->marking_num] <
                  max_TCTL_time[one_marking[X1->marking_num].next[i]] +
                      one_marking[X1->marking_num].time[i])
                max_TCTL_time[X1->marking_num] =
                    max_TCTL_time[one_marking[X1->marking_num].next[i]] +
                    one_marking[X1->marking_num].time[i];
            }
          }
          X = (marking_to_marking *)malloc(sizeof(marking_to_marking));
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
      c = Z;
      a = union_set(a, c);
      X1 = c;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???c?????????
    }
    Z = NULL;
    if (strcmp(phi->math, "<=") == 0) {
      for (X1 = a; X1 != NULL; X1 = X1->next) {
        if (max_TCTL_time[X1->marking_num] <= limit_num) {
          X = (marking_to_marking *)malloc(sizeof(marking_to_marking));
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
      X1 = a;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???a?????????
      return Z;
    }
    if (strcmp(phi->math, "<") == 0) {
      for (X1 = a; X1 != NULL; X1 = X1->next) {
        if (max_TCTL_time[X1->marking_num] < limit_num) {
          X = (marking_to_marking *)malloc(sizeof(marking_to_marking));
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
      X1 = a;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???a?????????
      return Z;
    }
    if (strcmp(phi->math, ">=") == 0) {
      for (X1 = a; X1 != NULL; X1 = X1->next) {
        if (min_TCTL_time[X1->marking_num] >= limit_num) {
          X = (marking_to_marking *)malloc(sizeof(marking_to_marking));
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
      X1 = a;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???a?????????
      return Z;
    }
    if (strcmp(phi->math, ">") == 0) {
      for (X1 = a; X1 != NULL; X1 = X1->next) {
        if (min_TCTL_time[X1->marking_num] > limit_num) {
          X = (marking_to_marking *)malloc(sizeof(marking_to_marking));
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
      X1 = a;
      while (X1 != NULL) {
        X2 = X1->next;
        free(X1);
        X1 = X2;
      }  // ???a?????????
      return Z;
    }
  }
  return nullptr;

  return nullptr;
}

}  // namespace ptopner
