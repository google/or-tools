predicate ortools_table_bool(array[int] of var bool: x, array[int] of bool: t);
predicate fzn_table_bool(array[int] of var bool: x,
                         array[int, int] of bool: t) =
    if card(index_set_1of2(t)) = 0 then
        false
    elseif length(x) = 0 then
        true
    else
        ortools_table_bool(x, array1d(t))
    endif;

