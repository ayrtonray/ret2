(* Model of the round assignment and past-time rejection in section 3.2. *)
Theory iret2
Ancestors integer

Definition assign_round_def:
  assign_round NONE (t:int) = SOME (0:num) /\
  assign_round (SOME (current_time, current_round)) t =
    if t < current_time then NONE
    else if t = current_time then SOME (current_round + 1)
    else SOME 0
End

Theorem no_current_round:
  !t. assign_round NONE t = SOME 0
Proof
  rw [assign_round_def]
QED

Theorem past_rejected:
  !ct cr t. t < ct ==> assign_round (SOME (ct,cr)) t = NONE
Proof
  rw [assign_round_def]
QED

Theorem same_time_increments:
  !ct cr. assign_round (SOME (ct,cr)) ct = SOME (cr + 1)
Proof
  rw [assign_round_def]
QED

Theorem later_time_resets:
  !ct cr t. ct < t ==> assign_round (SOME (ct,cr)) t = SOME 0
Proof
  rw [assign_round_def] >>
  metis_tac [INT_LT_ANTISYM]
QED
