predicate ortools_table_int(array[int] of var int: x, array[int] of int: t);
predicate fzn_table_int(array[int] of var int: x, array[int, int] of int: t) =
    if card(index_set_1of2(t)) = 0 then
        false
    elseif length(x) = 0 then
        true
    else
        ortools_table_int(x, array1d(t))
    endif;


