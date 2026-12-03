A[] not deadlock
sup{TaskF.Done}: TaskF.respF
inf{TaskF.Done}: TaskF.respF
sup{TaskF.Done}: TaskF.dispRespF
inf{TaskF.Done}: TaskF.dispRespF
sup{TaskF.Done}: TaskF.initWaitF
inf{TaskF.Done}: TaskF.initWaitF
sup{TaskA.IdleWaitPeriod}: TaskA.respA
sup{TaskB.Idle && TaskB.doneB}: TaskB.respB
