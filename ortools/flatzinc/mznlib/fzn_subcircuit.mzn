%-----------------------------------------------------------------------------%
% Constrains the elements of 'x' to define a circuit where 'x[i] = j' means
% that 'j' is the successor of 'i'.
%-----------------------------------------------------------------------------%

predicate fzn_subcircuit(array[int] of var int: x) =
  if length(x) = 0 then
    true
  else
    ortools_subcircuit(array1d(x), min(index_set(x)))
  endif;

predicate ortools_subcircuit(array[int] of var int: x, int: base);

%-----------------------------------------------------------------------------%
%-----------------------------------------------------------------------------%

