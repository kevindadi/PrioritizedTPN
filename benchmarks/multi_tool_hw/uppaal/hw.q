A[] not deadlock
A[] (TaskF.Done imply TaskF.respF <= 19)
A[] (TaskF.Done imply TaskF.respF <= 20)
A[] (TaskF.Done imply TaskF.respF >= 8)
sup{TaskF.Done}: TaskF.respF
inf{TaskF.Done}: TaskF.respF
sup{TaskA.IdleWaitPeriod}: TaskA.respA
inf{TaskA.IdleWaitPeriod}: TaskA.respA
sup{TaskB.Idle && TaskB.doneB}: TaskB.respB
inf{TaskB.Idle && TaskB.doneB}: TaskB.respB
